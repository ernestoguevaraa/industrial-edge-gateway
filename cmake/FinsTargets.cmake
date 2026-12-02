# Omron FINS/UDP module targets (MVP 4), shared by the main build (gateway/CMakeLists.txt) and the
# standalone build (standalone/fins/CMakeLists.txt).
#
# Only the C++ standard library and POSIX sockets are used: no FetchContent, no find_package of a
# third-party library, no link to open62541, libmodbus, Paho, SQLite, spdlog, yaml-cpp or
# nlohmann_json. The dependency-guard test below enforces this on the sources.
#
# Inputs:
#   IEG_FINS_GATEWAY_DIR  the repository's gateway/ directory
#   IEG_FINS_BUILD_TESTS  build and register the FINS tests (CTest label "fins")
# Requires gateway_set_warnings() (cmake/CompilerWarnings.cmake) and Threads::Threads.

if(NOT IEG_FINS_GATEWAY_DIR)
  message(FATAL_ERROR "FinsTargets.cmake: set IEG_FINS_GATEWAY_DIR to the gateway/ directory")
endif()
set(_fins_dir "${IEG_FINS_GATEWAY_DIR}")

# Transport-independent FINS logic, no I/O: FINS header, Memory Area Read (01 01) DM word (0x82)
# requests, response classification, error vocabulary, the IFinsClient interface (step 1), DM
# value decoders and the retry/backoff policy (step 2). Besides the FINS headers it uses only the
# header-only ieg/domain/telemetry.hpp (std only) and the private common/backoff.hpp (std only).
add_library(
  gateway_fins_protocol STATIC "${_fins_dir}/src/fins/fins_frame.cpp" "${_fins_dir}/src/fins/fins_client.cpp"
                               "${_fins_dir}/src/fins/dm_decoder.cpp" "${_fins_dir}/src/fins/retry_policy.cpp")
target_include_directories(gateway_fins_protocol PUBLIC "${_fins_dir}/include" PRIVATE "${_fins_dir}/src")
target_compile_features(gateway_fins_protocol PUBLIC cxx_std_20)
gateway_set_warnings(gateway_fins_protocol)

# Read-only FINS/UDP client over POSIX sockets.
add_library(gateway_fins_udp STATIC "${_fins_dir}/src/fins/fins_udp_client.cpp")
target_link_libraries(gateway_fins_udp PUBLIC gateway_fins_protocol)
gateway_set_warnings(gateway_fins_udp)

# OmronFinsSource (IAcquisitionSource): read planning, polling, retry/backoff, status. Uses the
# header-only, std-only ieg/acquisition/acquisition_source.hpp. The runtime creates one per
# "fins" device (gateway/src/runtime/fins_source_factory.*).
add_library(gateway_fins_source STATIC "${_fins_dir}/src/fins/omron_fins_source.cpp"
                                       "${_fins_dir}/src/fins/dm_read_plan.cpp")
target_include_directories(gateway_fins_source PRIVATE "${_fins_dir}/src")
target_link_libraries(gateway_fins_source PUBLIC gateway_fins_udp Threads::Threads)
gateway_set_warnings(gateway_fins_source)

if(IEG_FINS_BUILD_TESTS)
  # The FINS tests use a tiny local harness (tests/fins/fins_test_harness.hpp) instead of
  # GoogleTest, so they need nothing that FetchContent would download.
  add_executable(fins_frame_tests "${_fins_dir}/tests/fins/fins_frame_test.cpp")
  target_include_directories(fins_frame_tests PRIVATE "${_fins_dir}/tests")
  target_link_libraries(fins_frame_tests PRIVATE gateway_fins_protocol)
  gateway_set_warnings(fins_frame_tests)

  add_executable(fins_udp_client_tests "${_fins_dir}/tests/fins/fins_udp_client_test.cpp")
  target_include_directories(fins_udp_client_tests PRIVATE "${_fins_dir}/tests")
  target_link_libraries(fins_udp_client_tests PRIVATE gateway_fins_udp Threads::Threads)
  gateway_set_warnings(fins_udp_client_tests)

  add_executable(fins_decoder_tests "${_fins_dir}/tests/fins/dm_decoder_test.cpp")
  target_include_directories(fins_decoder_tests PRIVATE "${_fins_dir}/tests")
  target_link_libraries(fins_decoder_tests PRIVATE gateway_fins_protocol)
  gateway_set_warnings(fins_decoder_tests)

  add_executable(fins_retry_policy_tests "${_fins_dir}/tests/fins/retry_policy_test.cpp")
  target_include_directories(fins_retry_policy_tests PRIVATE "${_fins_dir}/tests")
  target_link_libraries(fins_retry_policy_tests PRIVATE gateway_fins_udp Threads::Threads)
  gateway_set_warnings(fins_retry_policy_tests)

  add_executable(fins_read_plan_tests "${_fins_dir}/tests/fins/dm_read_plan_test.cpp")
  target_include_directories(fins_read_plan_tests PRIVATE "${_fins_dir}/tests" "${_fins_dir}/src")
  target_link_libraries(fins_read_plan_tests PRIVATE gateway_fins_source)
  gateway_set_warnings(fins_read_plan_tests)

  add_executable(fins_source_tests "${_fins_dir}/tests/fins/omron_fins_source_test.cpp")
  target_include_directories(fins_source_tests PRIVATE "${_fins_dir}/tests")
  target_link_libraries(fins_source_tests PRIVATE gateway_fins_source Threads::Threads)
  gateway_set_warnings(fins_source_tests)

  add_test(NAME fins_frame_tests COMMAND fins_frame_tests)
  add_test(NAME fins_read_plan_tests COMMAND fins_read_plan_tests)
  add_test(NAME fins_source_tests COMMAND fins_source_tests)
  add_test(NAME fins_udp_client_tests COMMAND fins_udp_client_tests)
  add_test(NAME fins_decoder_tests COMMAND fins_decoder_tests)
  add_test(NAME fins_retry_policy_tests COMMAND fins_retry_policy_tests)
  add_test(NAME fins_dependency_guard
           COMMAND "${CMAKE_COMMAND}" -DIEG_FINS_GATEWAY_DIR=${_fins_dir} -P
                   "${CMAKE_CURRENT_LIST_DIR}/FinsDependencyGuard.cmake")
  set_tests_properties(
    fins_frame_tests fins_udp_client_tests fins_decoder_tests fins_retry_policy_tests fins_read_plan_tests
    fins_source_tests fins_dependency_guard PROPERTIES LABELS fins TIMEOUT 60)
endif()

unset(_fins_dir)
