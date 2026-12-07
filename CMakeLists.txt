cmake_minimum_required(VERSION 3.20)
project(limit_order_book LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

# Header-only matching engine.
add_library(lob INTERFACE)
target_include_directories(lob INTERFACE include)

if(MSVC)
  set(LOB_WARNINGS /W4 /permissive- /utf-8)
else()
  set(LOB_WARNINGS -Wall -Wextra -Wpedantic)
endif()

add_executable(lob_server server/main.cpp)
target_include_directories(lob_server PRIVATE server)
target_link_libraries(lob_server PRIVATE lob)
target_compile_options(lob_server PRIVATE ${LOB_WARNINGS})
if(WIN32)
  target_link_libraries(lob_server PRIVATE ws2_32)
endif()

add_executable(lob_tests tests/test_main.cpp tests/test_protocol.cpp)
target_include_directories(lob_tests PRIVATE server tests)
target_link_libraries(lob_tests PRIVATE lob)
target_compile_options(lob_tests PRIVATE ${LOB_WARNINGS})

add_executable(lob_bench bench/bench_main.cpp)
target_include_directories(lob_bench PRIVATE tests)
target_link_libraries(lob_bench PRIVATE lob)
target_compile_options(lob_bench PRIVATE ${LOB_WARNINGS})

enable_testing()
add_test(NAME unit COMMAND lob_tests)
find_program(NODE node)
if(NODE)
  add_test(NAME e2e COMMAND ${NODE} ${CMAKE_SOURCE_DIR}/tests/e2e_ws.mjs $<TARGET_FILE:lob_server>)
endif()
