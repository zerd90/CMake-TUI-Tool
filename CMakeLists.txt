cmake_minimum_required(VERSION 3.20)
project(cmake-tui-tool VERSION 1.2.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(FTXUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(FTXUI_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
set(JSON_Install OFF CACHE BOOL "" FORCE)

add_subdirectory(third_party/ftxui EXCLUDE_FROM_ALL)
add_subdirectory(third_party/json EXCLUDE_FROM_ALL)

find_package(Threads REQUIRED)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
foreach(cfg DEBUG RELEASE RELWITHDEBINFO MINSIZEREL)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_${cfg} ${CMAKE_BINARY_DIR})
endforeach()

add_library(ctt_core
    src/util.cpp
    src/config.cpp
    src/toolchain.cpp
    src/cmake_ops.cpp
    src/process.cpp)
target_include_directories(ctt_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(ctt_core PUBLIC nlohmann_json::nlohmann_json Threads::Threads)
if(NOT MSVC)
    target_compile_options(ctt_core PRIVATE -Wall -Wextra -Wpedantic)
else()
    target_compile_options(ctt_core PRIVATE /W4 /permissive- /utf-8)
endif()

add_executable(cmake-tui-tool
    src/main.cpp
    src/app.cpp
    src/actions.cpp
    src/ui.cpp)
target_link_libraries(cmake-tui-tool PRIVATE ctt_core ftxui::component)
if(NOT MSVC)
    target_compile_options(cmake-tui-tool PRIVATE -Wall -Wextra -Wpedantic)
else()
    target_compile_options(cmake-tui-tool PRIVATE /W4 /permissive- /utf-8)
endif()

add_executable(scan src/scan_main.cpp)
target_link_libraries(scan PRIVATE ctt_core)
if(NOT MSVC)
    target_compile_options(scan PRIVATE -Wall -Wextra -Wpedantic)
else()
    target_compile_options(scan PRIVATE /W4 /permissive- /utf-8)
endif()

enable_testing()
add_executable(ctt_tests tests/core_tests.cpp)
target_link_libraries(ctt_tests PRIVATE ctt_core)
if(NOT MSVC)
    target_compile_options(ctt_tests PRIVATE -Wall -Wextra -Wpedantic)
else()
    target_compile_options(ctt_tests PRIVATE /W4 /permissive- /utf-8)
endif()
add_test(NAME core COMMAND ctt_tests)
