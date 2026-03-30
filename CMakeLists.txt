cmake_minimum_required(VERSION 3.16)
project(systop VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_executable(systop
    src/main.cpp
    src/gpu.cpp
    src/cpu.cpp
    src/memory.cpp
    src/network.cpp
    src/power.cpp
    src/renderer.cpp
    src/themes.cpp
    src/sysfs.cpp
    src/socket_api.cpp
)

target_include_directories(systop PRIVATE include)
target_link_libraries(systop PRIVATE)

# Headless daemon — no TUI, just collect + serve on unix socket
set(SHARED_SOURCES
    src/gpu.cpp
    src/cpu.cpp
    src/memory.cpp
    src/network.cpp
    src/power.cpp
    src/sysfs.cpp
    src/socket_api.cpp
)

add_executable(systopd
    src/daemon.cpp
    ${SHARED_SOURCES}
)

target_include_directories(systopd PRIVATE include)
target_link_libraries(systopd PRIVATE)

install(TARGETS systop systopd DESTINATION bin)
