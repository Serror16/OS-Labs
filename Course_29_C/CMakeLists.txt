cmake_minimum_required(VERSION 3.16)
project(course29_messenger_c LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

find_package(Threads REQUIRED)
find_package(SQLite3 REQUIRED)
find_path(ZMQ_INCLUDE_DIR NAMES zmq.h)
find_library(ZMQ_LIBRARY NAMES zmq libzmq)
if(NOT ZMQ_INCLUDE_DIR OR NOT ZMQ_LIBRARY)
    message(FATAL_ERROR "ZeroMQ development files (zmq.h and libzmq) are required")
endif()

add_executable(messenger_server src/server.c src/database.c src/protocol.c)
target_include_directories(messenger_server PRIVATE ${ZMQ_INCLUDE_DIR} ${SQLite3_INCLUDE_DIRS})
target_link_libraries(messenger_server PRIVATE ${ZMQ_LIBRARY} ${SQLite3_LIBRARIES})

add_executable(messenger_client src/client.c src/protocol.c)
target_include_directories(messenger_client PRIVATE ${ZMQ_INCLUDE_DIR})
target_link_libraries(messenger_client PRIVATE ${ZMQ_LIBRARY} Threads::Threads)

if(MSVC)
    message(FATAL_ERROR "The C client uses pthreads; build with GCC/Clang (MSYS2 on Windows)")
else()
    target_compile_options(messenger_server PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(messenger_client PRIVATE -Wall -Wextra -Wpedantic)
endif()
