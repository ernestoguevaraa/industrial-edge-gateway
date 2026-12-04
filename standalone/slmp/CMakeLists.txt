# Standalone build of the Mitsubishi SLMP module (MVP 5).
#
#   cmake -S standalone/slmp -B build-slmp
#   cmake --build build-slmp --parallel
#   ctest --test-dir build-slmp --output-on-failure
#
# A separate CMake project: it never includes cmake/Dependencies.cmake, so it triggers no
# FetchContent download and needs no third-party package. Only a C++20 compiler, CMake and POSIX
# sockets. The same sources are also built by the main project (gateway/CMakeLists.txt).
cmake_minimum_required(VERSION 3.25)

project(
  ieg_slmp_standalone
  VERSION 0.1.0
  DESCRIPTION "Industrial Edge Gateway - read-only Mitsubishi SLMP (3E binary, TCP) module (standalone)"
  LANGUAGES CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE
      Debug
      CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF) # -std=c++20, not gnu++20
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

get_filename_component(IEG_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)

option(IEG_SLMP_BUILD_TESTS "Build the SLMP tests" ON)
# Warnings are errors by default here, as in the standalone FINS build.
option(GATEWAY_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ON)

include("${IEG_REPO_ROOT}/cmake/CompilerWarnings.cmake")

# CMake built-in module (pthread; the fake PLC server of the tests runs a thread); downloads nothing.
find_package(Threads REQUIRED)
if(IEG_SLMP_BUILD_TESTS)
  enable_testing()
endif()

set(IEG_SLMP_GATEWAY_DIR "${IEG_REPO_ROOT}/gateway")
include("${IEG_REPO_ROOT}/cmake/SlmpTargets.cmake")
