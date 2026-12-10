cmake_minimum_required(VERSION 3.16)

project(OS_Lab6 LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "OS_Lab6 uses the Windows API.")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(ZMQ REQUIRED IMPORTED_TARGET libzmq)

add_executable(lab678_controller controller.cpp wire.hpp)
target_include_directories(lab678_controller PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(lab678_controller PRIVATE PkgConfig::ZMQ Threads::Threads)

add_executable(lab678_worker worker.cpp wire.hpp)
target_include_directories(lab678_worker PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(lab678_worker PRIVATE PkgConfig::ZMQ)

if(MSVC)
    target_compile_options(lab678_controller PRIVATE /W4)
    target_compile_options(lab678_worker PRIVATE /W4)
else()
    target_compile_options(lab678_controller PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(lab678_worker PRIVATE -Wall -Wextra -Wpedantic)
endif()
