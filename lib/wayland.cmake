# SPDX-FileCopyrightText: 2026 Smech <andreiionutstefan.smech@gmail.com>, <smech@smech.xyz>
# SPDX-License-Identifier: GPL-3.0-or-later
# The experimental Wayland engine: target winbar-wl (included from CMakeLists.txt).  Off by default; the X11 build is unchanged.
#   cmake -DWINBAR_WAYLAND=ON ... && make winbar-wl
# It compiles the shared widget code with WINBAR_WAYLAND defined (lib/x11_shim_wl.h instead of the X11 headers), the
# engine lib/application_wl.cpp instead of lib/application.cpp, and links no X11 library.  See WAYLAND-PORT.md.

find_package(PkgConfig REQUIRED)
find_package(glm REQUIRED)

set(WL_PKGS cairo pango pangocairo librsvg-2.0 freetype2 dbus-1 fontconfig xkbcommon wayland-client wayland-cursor glew gl libpipewire-0.3)
set(WL_LIBS)
set(WL_INCLUDES)
set(WL_CFLAGS)
foreach (pkg IN LISTS WL_PKGS)
    pkg_check_modules(WLD_${pkg} REQUIRED ${pkg})
    list(APPEND WL_LIBS ${WLD_${pkg}_LIBRARIES})
    list(APPEND WL_INCLUDES ${WLD_${pkg}_INCLUDE_DIRS})
    list(APPEND WL_CFLAGS ${WLD_${pkg}_CFLAGS_OTHER})
endforeach ()

# Generated protocol code (wayland-scanner), from the XML files the SmechBar front end already ships.
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
set(WL_PROTO_DIR ${CMAKE_SOURCE_DIR}/wayland/protocols)
set(WL_GEN_DIR ${CMAKE_BINARY_DIR}/wl-gen)
file(MAKE_DIRECTORY ${WL_GEN_DIR})
set(WL_GEN_SOURCES)
foreach (proto IN ITEMS xdg-shell wlr-layer-shell-unstable-v1 blur)
    add_custom_command(
            OUTPUT ${WL_GEN_DIR}/${proto}-client.h ${WL_GEN_DIR}/${proto}-protocol.c
            COMMAND ${WAYLAND_SCANNER} client-header ${WL_PROTO_DIR}/${proto}.xml ${WL_GEN_DIR}/${proto}-client.h
            COMMAND ${WAYLAND_SCANNER} private-code ${WL_PROTO_DIR}/${proto}.xml ${WL_GEN_DIR}/${proto}-protocol.c
            DEPENDS ${WL_PROTO_DIR}/${proto}.xml)
    list(APPEND WL_GEN_SOURCES ${WL_GEN_DIR}/${proto}-protocol.c)
endforeach ()

# Shared code (no X11 engine, no RandR dpi code, no PulseAudio) plus the engine and the one menu being ported.
file(GLOB WL_LIB_SOURCES ${CMAKE_SOURCE_DIR}/lib/*.cpp)
list(FILTER WL_LIB_SOURCES EXCLUDE REGEX "lib/(application|platform_x11|dpi|audio|volume_mapping|xbacklight)\\.cpp$")
set(WL_SRC_SOURCES
        ${CMAKE_SOURCE_DIR}/src/app_menu.cpp
        ${CMAKE_SOURCE_DIR}/src/components.cpp
        ${CMAKE_SOURCE_DIR}/src/settings_menu.cpp
        ${CMAKE_SOURCE_DIR}/src/config.cpp
        ${CMAKE_SOURCE_DIR}/src/globals.cpp
        ${CMAKE_SOURCE_DIR}/src/wl_support.cpp
        ${CMAKE_SOURCE_DIR}/src/start_menu_wl.cpp
        ${CMAKE_SOURCE_DIR}/src/main_wl.cpp)
set(WL_ENGINE ${CMAKE_SOURCE_DIR}/lib/application_wl.cpp)
if (NOT EXISTS ${WL_ENGINE})
    set(WL_ENGINE)
endif ()

add_executable(winbar-wl ${WL_LIB_SOURCES} ${WL_SRC_SOURCES} ${WL_ENGINE} ${WL_GEN_SOURCES})
target_compile_definitions(winbar-wl PRIVATE WINBAR_WAYLAND=1)
target_include_directories(winbar-wl PRIVATE ${CMAKE_SOURCE_DIR}/lib ${CMAKE_SOURCE_DIR}/src ${WL_GEN_DIR} ${WL_INCLUDES})
target_compile_options(winbar-wl PRIVATE ${WL_CFLAGS})
target_link_libraries(winbar-wl PRIVATE ${CMAKE_THREAD_LIBS_INIT} glm::glm ${WL_LIBS})

install(TARGETS winbar-wl RUNTIME DESTINATION bin)
