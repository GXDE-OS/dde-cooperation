# barrier -- mouse and keyboard sharing utility
# Copyright (C) 2012-2016 Symless Ltd.
# Copyright (C) 2009 Nick Bolton
#
# This package is free software; you can redistribute it and/or
# modify it under the terms of the GNU General Public License
# found in the file LICENSE that should have accompanied this file.
#
# This package is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program.  If not, see <http://www.gnu.org/licenses/>.

if (WIN32)
    file(GLOB headers "MSWindows*.h" "ImmuneKeysReader.h" "synwinhk.h")
    file(GLOB sources "MSWindows*.cpp" "ImmuneKeysReader.cpp")
elseif (APPLE)
    file(GLOB headers "OSX*.h" "IOSX*.h")
    file(GLOB sources "OSX*.cpp" "IOSX*.cpp" "OSX*.m" "OSX*.mm")
elseif (UNIX)
    file(GLOB headers "XWindows*.h" "wayland*.h")
    file(GLOB sources "XWindows*.cpp")

    if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
        file(GLOB wayland_headers "Wayland*.h")
        file(GLOB wayland_sources "Wayland*.cpp")
        list(APPEND headers ${wayland_headers})
        list(APPEND sources ${wayland_sources})
    endif()

    if (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND WAYLAND_SCANNER)
        set(WAYLAND_PROTOCOL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/wayland-protocols")
        set(WAYLAND_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/wayland-protocols")
        file(MAKE_DIRECTORY "${WAYLAND_GENERATED_DIR}")

        macro(generate_wayland_protocol name header)
            # Generate at configure time so the headers are available to all
            # targets (ClientApp/ServerApp include WaylandScreen.h) regardless
            # of the build order.
            execute_process(
                COMMAND ${WAYLAND_SCANNER} client-header
                        "${WAYLAND_PROTOCOL_DIR}/${name}.xml"
                        "${WAYLAND_GENERATED_DIR}/${header}"
                RESULT_VARIABLE result
                ERROR_VARIABLE error)
            if (NOT result EQUAL 0)
                message(FATAL_ERROR "wayland-scanner failed for ${name}: ${error}")
            endif()
            execute_process(
                COMMAND ${WAYLAND_SCANNER} private-code
                        "${WAYLAND_PROTOCOL_DIR}/${name}.xml"
                        "${WAYLAND_GENERATED_DIR}/${name}-protocol.c"
                RESULT_VARIABLE result
                ERROR_VARIABLE error)
            if (NOT result EQUAL 0)
                message(FATAL_ERROR "wayland-scanner failed for ${name}: ${error}")
            endif()
            list(APPEND sources "${WAYLAND_GENERATED_DIR}/${name}-protocol.c")
            list(APPEND headers "${WAYLAND_GENERATED_DIR}/${header}")
        endmacro()

        generate_wayland_protocol(hyprland-input-capture-v1
                                  hyprland-input-capture-v1-client-protocol.h)
        generate_wayland_protocol(wlr-virtual-pointer-unstable-v1
                                  wlr-virtual-pointer-unstable-v1-client-protocol.h)
        generate_wayland_protocol(virtual-keyboard-unstable-v1
                                  virtual-keyboard-unstable-v1-client-protocol.h)
        generate_wayland_protocol(wlr-data-control-unstable-v1
                                  wlr-data-control-unstable-v1-client-protocol.h)

        include_directories("${WAYLAND_GENERATED_DIR}")
    endif()
endif()

if (BARRIER_ADD_HEADERS)
    list(APPEND sources ${headers})
endif()

if (APPLE)
    list(APPEND inc
        /System/Library/Frameworks
    )
endif()

include_directories(${inc})
add_library(platform STATIC ${sources})
target_link_libraries(platform client ${libs})

if (UNIX)
    target_link_libraries(platform io net ipc synlib client ${libs})
endif()

if (APPLE)
    find_library(COCOA_LIBRARY Cocoa)
    target_link_libraries(platform ${COCOA_LIBRARY})
endif()
