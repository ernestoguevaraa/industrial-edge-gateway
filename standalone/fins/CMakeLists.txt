# Standalone build of the Omron FINS/UDP module (MVP 4).
#
#   cmake -S standalone/fins -B build-fins
#   cmake --build build-fins --parallel
#   ctest --test-dir build-fins --output-on-failure
#
# This is a separate CMake project: it never includes cmake/Dependencies.cmake, so it triggers no
# FetchContent download and needs no third-party package (open62541, libmodbus, Paho MQTT, SQLite,
# spdlog, yaml-cpp, nlohmann_json, GoogleTest). Only a C++20 compiler, CMake and POSIX sockets.
# The same sources are also built by the main project (gateway/CMakeLists.txt).
cmake_minimum_required(VERSION 3.25)

project(
  ieg_fins_standalone
  VERSION 0.1.0
  DESCRIPTION "Industrial Edge Gateway - read-only Omron FINS/UDP module (standalone)"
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

option(IEG_FINS_BUILD_TESTS "Build the FINS tests" ON)
# Warnings are errors by default here (the requirement for this module), unlike the main build.
option(GATEWAY_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ON)

# The project's warning set (-Wall -Wextra -Wpedantic -Wconversion ... and -Werror). The module
# has no dependencies of its own, so nothing else from the main build is needed.
include("${IEG_REPO_ROOT}/cmake/CompilerWarnings.cmake")

# CMake built-in module (pthread; the FINS source runs a worker thread); downloads nothing.
find_package(Threads REQUIRED)
if(IEG_FINS_BUILD_TESTS)
  enable_testing()
endif()

set(IEG_FINS_GATEWAY_DIR "${IEG_REPO_ROOT}/gateway")
include("${IEG_REPO_ROOT}/cmake/FinsTargets.cmake")
