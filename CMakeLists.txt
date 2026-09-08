# systop — build configuration.
#
# Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
# SPDX-License-Identifier: GPL-2.0-or-later
cmake_minimum_required(VERSION 3.16)
project(systop VERSION 1.1.0 LANGUAGES CXX)

include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Release is the sensible default for a tool people build by hand; without this
# a bare `cmake ..` silently produces an unoptimised binary.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# ── Install paths ───────────────────────────────────────────────
# Debian passes -DCMAKE_INSTALL_PREFIX=/usr, so sysconfdir must be forced to
# /etc rather than inheriting /usr/etc.
if(NOT DEFINED SYSTOP_SYSCONFDIR)
    if(CMAKE_INSTALL_PREFIX STREQUAL "/usr" OR CMAKE_INSTALL_PREFIX STREQUAL "/usr/local")
        set(SYSTOP_SYSCONFDIR "/etc")
    else()
        set(SYSTOP_SYSCONFDIR "${CMAKE_INSTALL_PREFIX}/etc")
    endif()
endif()
set(SYSTOP_RUNSTATEDIR "/run" CACHE STRING "Runtime state directory")

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/include/version.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/version.h"
    @ONLY
)

# ── Size and hardening options ──────────────────────────────────
option(SYSTOP_MINIMAL_BINARY "Optimise for size and drop unused sections" ON)

# Strip by default so a hand-built binary carries no symbol table.
#
# The Debian build turns this OFF and lets dh_strip do the stripping instead.
# That is not a preference: dh_strip is what generates the -dbgsym package and
# what honours DEB_BUILD_OPTIONS=nostrip, and pre-stripped binaries also draw
# the lintian tag binary-from-other-architecture's cousin
# "unstripped-binary-or-object" handling into an inconsistent state.
option(SYSTOP_STRIP "Strip symbols at link time" ON)

# Link-time optimisation. On by default: it more than halves the binary, lets
# the linker discard whole unreachable subsystems, and inlines across
# translation units so the remaining machine code no longer maps cleanly onto
# the original functions. The build cost is negligible at this size.
option(SYSTOP_LTO "Enable link-time optimisation" ON)

add_library(systop_flags INTERFACE)
target_compile_options(systop_flags INTERFACE
    -Wall -Wextra -Wpedantic
    -Wshadow -Wformat=2 -Wconversion -Wsign-conversion -Wdouble-promotion
    # This is a read-only monitor: no RTTI and no exception machinery is used
    # anywhere, and dropping both removes a lot of metadata from the binary.
    -fno-rtti
    -fno-exceptions
    -fstack-protector-strong
    $<$<BOOL:${SYSTOP_MINIMAL_BINARY}>:-ffunction-sections>
    $<$<BOOL:${SYSTOP_MINIMAL_BINARY}>:-fdata-sections>
    $<$<BOOL:${SYSTOP_MINIMAL_BINARY}>:-fvisibility=hidden>
    $<$<BOOL:${SYSTOP_MINIMAL_BINARY}>:-fvisibility-inlines-hidden>
    $<$<BOOL:${SYSTOP_MINIMAL_BINARY}>:-fno-ident>
)
target_link_options(systop_flags INTERFACE
    -Wl,-z,relro -Wl,-z,now
    $<$<BOOL:${SYSTOP_MINIMAL_BINARY}>:-Wl,--gc-sections>
    $<$<BOOL:${SYSTOP_MINIMAL_BINARY}>:-Wl,--as-needed>
    # -s drops the symbol table; --build-id=none removes the note section that
    # would otherwise still identify the exact build.
    $<$<BOOL:${SYSTOP_STRIP}>:-Wl,-s>
    $<$<BOOL:${SYSTOP_STRIP}>:-Wl,--build-id=none>
)

if(SYSTOP_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT ipo_ok OUTPUT ipo_msg)
    if(ipo_ok)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
    else()
        message(WARNING "LTO requested but unavailable: ${ipo_msg}")
    endif()
endif()

# ── Sources ─────────────────────────────────────────────────────
# Collection and serialisation, shared by both binaries.
add_library(systop_core STATIC
    src/config.cpp
    src/deps.cpp
    src/metriclog.cpp
    src/sysfs.cpp
    src/gpu.cpp
    src/cpu.cpp
    src/memory.cpp
    src/network.cpp
    src/power.cpp
    src/snapshot.cpp
    src/socket_api.cpp
)
target_include_directories(systop_core
    PUBLIC include "${CMAKE_CURRENT_BINARY_DIR}/generated"
)
# GPU collection runs on its own thread so a stalled card cannot delay a sample.
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

target_link_libraries(systop_core PUBLIC systop_flags Threads::Threads)

# Interactive renderer.
add_executable(systop
    src/main.cpp
    src/renderer.cpp
    src/themes.cpp
)
target_link_libraries(systop PRIVATE systop_core)

# Headless collector daemon.
add_executable(systopd src/daemon.cpp)
target_link_libraries(systopd PRIVATE systop_core)

# ── Install ─────────────────────────────────────────────────────
install(TARGETS systop systopd RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

# These destinations are deliberately relative. An absolute path built from
# CMAKE_INSTALL_PREFIX is fixed at configure time, so `cmake --install
# --prefix /usr` would silently keep writing under the configured prefix and
# drop system integration files into /usr/local/lib, where systemd and udev do
# not look for them.
install(FILES systopd.service
        DESTINATION lib/systemd/system)

install(FILES packaging/systop.conf
        DESTINATION ${SYSTOP_SYSCONFDIR}/systop)

install(FILES packaging/60-systop-rapl.rules
        DESTINATION lib/udev/rules.d)

install(FILES packaging/systop.sysusers
        DESTINATION lib/sysusers.d RENAME systop.conf)

install(FILES packaging/systop.tmpfiles
        DESTINATION lib/tmpfiles.d RENAME systop.conf)

install(FILES packaging/systop.logrotate
        DESTINATION ${SYSTOP_SYSCONFDIR}/logrotate.d RENAME systop)

install(FILES docs/systop.1        DESTINATION ${CMAKE_INSTALL_MANDIR}/man1 OPTIONAL)
install(FILES docs/systop.conf.5   DESTINATION ${CMAKE_INSTALL_MANDIR}/man5 OPTIONAL)
install(FILES docs/systopd.8       DESTINATION ${CMAKE_INSTALL_MANDIR}/man8 OPTIONAL)
