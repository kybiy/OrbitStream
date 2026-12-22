cmake_minimum_required(VERSION 3.28)

project(OrbitStream
    VERSION 0.1.0
    DESCRIPTION "Native low-latency game streaming for Windows"
    LANGUAGES CXX)

if(NOT WIN32 OR NOT MSVC)
    message(FATAL_ERROR "OrbitStream currently targets Windows x64 with MSVC only.")
endif()

set(ORBIT_UPDATE_FEED "" CACHE STRING "Default update source: owner/repo on GitHub, or an https URL (empty = the user enters it)")
option(ORBIT_BUILD_TESTS "Build GoogleTest suites" ON)
option(ORBIT_BUILD_TOOLS "Build developer tools (capture preview, encoder bench, ...)" ON)
option(ORBIT_ENABLE_ASAN "Instrument with MSVC AddressSanitizer (never for distribution)" OFF)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# Static CRT: the packaged executables need no Visual C++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(cmake/OrbitCompileOptions.cmake)

configure_file(cmake/Version.h.in "${CMAKE_BINARY_DIR}/generated/orbit/Version.h" @ONLY)

find_package(ffnvcodec CONFIG QUIET)
find_path(FFNVCODEC_INCLUDE_DIR NAMES ffnvcodec/nvEncodeAPI.h REQUIRED)
find_package(Opus CONFIG REQUIRED)

add_subdirectory(src)

if(ORBIT_BUILD_TOOLS)
    add_subdirectory(tools)
endif()

if(ORBIT_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
