cmake_minimum_required(VERSION 3.16)
project(Win8Lock LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(Qt6 REQUIRED COMPONENTS Core Gui Qml Quick)
find_library(PAM_LIBRARY pam REQUIRED)

find_package(PkgConfig REQUIRED)
pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
pkg_check_modules(WAYLAND_CURSOR REQUIRED IMPORTED_TARGET wayland-cursor)
pkg_check_modules(XKBCOMMON REQUIRED IMPORTED_TARGET xkbcommon)
pkg_get_variable(WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

# ext-session-lock-v1 client protocol (generated with wayland-scanner)
set(LOCK_XML ${WAYLAND_PROTOCOLS_DIR}/staging/ext-session-lock/ext-session-lock-v1.xml)
set(LOCK_GEN ${CMAKE_CURRENT_BINARY_DIR}/protocol)
file(MAKE_DIRECTORY ${LOCK_GEN})
add_custom_command(
    OUTPUT ${LOCK_GEN}/ext-session-lock-v1-client-protocol.h
           ${LOCK_GEN}/ext-session-lock-v1-protocol.c
    COMMAND ${WAYLAND_SCANNER} client-header ${LOCK_XML} ${LOCK_GEN}/ext-session-lock-v1-client-protocol.h
    COMMAND ${WAYLAND_SCANNER} private-code  ${LOCK_XML} ${LOCK_GEN}/ext-session-lock-v1-protocol.c
    DEPENDS ${LOCK_XML}
    VERBATIM
)
# Separate target so the generated C code is not built with the strict C++ flags below
add_library(ext_session_lock_protocol STATIC ${LOCK_GEN}/ext-session-lock-v1-protocol.c)
target_include_directories(ext_session_lock_protocol SYSTEM PUBLIC ${LOCK_GEN})
target_link_libraries(ext_session_lock_protocol PUBLIC PkgConfig::WAYLAND_CLIENT)
set_target_properties(ext_session_lock_protocol PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_executable(Win8Lock
    main.cpp
    lockmanager.cpp
    lockmanager.h
    resources.qrc
)

target_link_libraries(Win8Lock PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::Qml
    Qt6::Quick
    ext_session_lock_protocol
    PkgConfig::WAYLAND_CLIENT
    PkgConfig::WAYLAND_CURSOR
    PkgConfig::XKBCOMMON
    ${PAM_LIBRARY}
)


# --------------------------------------------------
# ⚠️ Shared warnings & sanitizers config (Linux only)
# --------------------------------------------------
option(ENABLE_STRICT_BUILD "Treat warnings as errors" ON)
option(ENABLE_SANITIZERS "Enable sanitizers" OFF)

function(apply_strict_flags target)
    # Only GCC/Clang on Linux
    if (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")

        target_compile_options(${target} PRIVATE
            -Wall -Wextra -Wpedantic
            -Wshadow -Wconversion -Wsign-conversion
            -Wnull-dereference -Wdouble-promotion -Wformat=2
            -Wold-style-cast -Woverloaded-virtual -Wnon-virtual-dtor
            -Wduplicated-cond -Wduplicated-branches -Wlogical-op -Wuseless-cast
            -Wcast-align -Wcast-qual -Wfloat-equal -Wundef -Wswitch-enum
            -Wzero-as-null-pointer-constant
            -Wno-unused-parameter
            -Wno-missing-field-initializers
        )

        if (ENABLE_STRICT_BUILD)
            target_compile_options(${target} PRIVATE -Werror)
        endif()

        if (ENABLE_SANITIZERS)
            target_compile_options(${target} PRIVATE
                -fsanitize=address,undefined -fno-omit-frame-pointer)
            target_link_options(${target} PRIVATE
                -fsanitize=address,undefined)
        endif()
    endif()
endfunction()

apply_strict_flags(Win8Lock) 

# --------------------------------------------------
# ccls / clangd support
# --------------------------------------------------
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

