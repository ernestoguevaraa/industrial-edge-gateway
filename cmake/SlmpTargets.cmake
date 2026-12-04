# Mitsubishi SLMP (3E binary over TCP) module targets (MVP 5), shared by the main build
# (gateway/CMakeLists.txt) and the standalone build (standalone/slmp/CMakeLists.txt).
#
# Only the C++ standard library and POSIX sockets are used: no external SLMP/MC protocol library,
# no FetchContent, no find_package of a third-party library, no link to open62541, libmodbus, Paho,
# SQLite, spdlog, yaml-cpp or nlohmann_json. The dependency-guard test below enforces this.
#
# Inputs:
#   IEG_SLMP_GATEWAY_DIR  the repository's gateway/ directory
#   IEG_SLMP_BUILD_TESTS  build and register the SLMP tests (CTest label "slmp")
# Requires gateway_set_warnings() (cmake/CompilerWarnings.cmake) and Threads::Threads.

if(NOT IEG_SLMP_GATEWAY_DIR)
  message(FATAL_ERROR "SlmpTargets.cmake: set IEG_SLMP_GATEWAY_DIR to the gateway/ directory")
endif()
set(_slmp_dir "${IEG_SLMP_GATEWAY_DIR}")

# Transport-independent SLMP logic, no I/O: 3E binary Device Read (0401/0000) request for D words
# (0xA8) -- the only command that can be encoded --, request validation, response header and data
# classification, error vocabulary and the ISlmpClient interface (step 1); D-register value
# decoders and the retry/reconnect/backoff policy (step 2). Besides the SLMP headers it uses only
# the header-only ieg/domain/telemetry.hpp (std only) and the private common/backoff.hpp (std only).
add_library(
  gateway_slmp_protocol STATIC "${_slmp_dir}/src/slmp/slmp_frame.cpp" "${_slmp_dir}/src/slmp/slmp_client.cpp"
                               "${_slmp_dir}/src/slmp/register_decoder.cpp" "${_slmp_dir}/src/slmp/retry_policy.cpp")
target_include_directories(gateway_slmp_protocol PUBLIC "${_slmp_dir}/include" PRIVATE "${_slmp_dir}/src")
target_compile_features(gateway_slmp_protocol PUBLIC cxx_std_20)
gateway_set_warnings(gateway_slmp_protocol)

# Read-only SLMP client over one POSIX TCP connection (step 1).
add_library(gateway_slmp_tcp STATIC "${_slmp_dir}/src/slmp/slmp_tcp_client.cpp")
target_link_libraries(gateway_slmp_tcp PUBLIC gateway_slmp_protocol)
gateway_set_warnings(gateway_slmp_tcp)

# MitsubishiSlmpSource (IAcquisitionSource, step 2): read planning, polling, connection control,
# retry/backoff, status. Uses the header-only, std-only ieg/acquisition/acquisition_source.hpp.
add_library(gateway_slmp_source STATIC "${_slmp_dir}/src/slmp/mitsubishi_slmp_source.cpp"
                                       "${_slmp_dir}/src/slmp/d_read_plan.cpp")
target_include_directories(gateway_slmp_source PRIVATE "${_slmp_dir}/src")
target_link_libraries(gateway_slmp_source PUBLIC gateway_slmp_tcp Threads::Threads)
gateway_set_warnings(gateway_slmp_source)

if(IEG_SLMP_BUILD_TESTS)
  # Like the FINS tests, the SLMP tests use a tiny local harness (tests/slmp/slmp_test_harness.hpp)
  # instead of GoogleTest, so they need nothing that FetchContent would download.
  add_executable(slmp_frame_tests "${_slmp_dir}/tests/slmp/slmp_frame_test.cpp")
  target_include_directories(slmp_frame_tests PRIVATE "${_slmp_dir}/tests")
  target_link_libraries(slmp_frame_tests PRIVATE gateway_slmp_protocol)
  gateway_set_warnings(slmp_frame_tests)

  add_executable(slmp_tcp_client_tests "${_slmp_dir}/tests/slmp/slmp_tcp_client_test.cpp")
  target_include_directories(slmp_tcp_client_tests PRIVATE "${_slmp_dir}/tests")
  target_link_libraries(slmp_tcp_client_tests PRIVATE gateway_slmp_tcp Threads::Threads)
  gateway_set_warnings(slmp_tcp_client_tests)

  add_executable(slmp_decoder_tests "${_slmp_dir}/tests/slmp/register_decoder_test.cpp")
  target_include_directories(slmp_decoder_tests PRIVATE "${_slmp_dir}/tests")
  target_link_libraries(slmp_decoder_tests PRIVATE gateway_slmp_protocol)
  gateway_set_warnings(slmp_decoder_tests)

  add_executable(slmp_retry_policy_tests "${_slmp_dir}/tests/slmp/retry_policy_test.cpp")
  target_include_directories(slmp_retry_policy_tests PRIVATE "${_slmp_dir}/tests")
  target_link_libraries(slmp_retry_policy_tests PRIVATE gateway_slmp_tcp Threads::Threads)
  gateway_set_warnings(slmp_retry_policy_tests)

  add_executable(slmp_read_plan_tests "${_slmp_dir}/tests/slmp/d_read_plan_test.cpp")
  target_include_directories(slmp_read_plan_tests PRIVATE "${_slmp_dir}/tests" "${_slmp_dir}/src")
  target_link_libraries(slmp_read_plan_tests PRIVATE gateway_slmp_source)
  gateway_set_warnings(slmp_read_plan_tests)

  add_executable(slmp_source_tests "${_slmp_dir}/tests/slmp/mitsubishi_slmp_source_test.cpp")
  target_include_directories(slmp_source_tests PRIVATE "${_slmp_dir}/tests")
  target_link_libraries(slmp_source_tests PRIVATE gateway_slmp_source Threads::Threads)
  gateway_set_warnings(slmp_source_tests)

  add_test(NAME slmp_frame_tests COMMAND slmp_frame_tests)
  add_test(NAME slmp_tcp_client_tests COMMAND slmp_tcp_client_tests)
  add_test(NAME slmp_decoder_tests COMMAND slmp_decoder_tests)
  add_test(NAME slmp_retry_policy_tests COMMAND slmp_retry_policy_tests)
  add_test(NAME slmp_read_plan_tests COMMAND slmp_read_plan_tests)
  add_test(NAME slmp_source_tests COMMAND slmp_source_tests)
  add_test(NAME slmp_dependency_guard
           COMMAND "${CMAKE_COMMAND}" -DIEG_SLMP_GATEWAY_DIR=${_slmp_dir} -P
                   "${CMAKE_CURRENT_LIST_DIR}/SlmpDependencyGuard.cmake")
  set_tests_properties(
    slmp_frame_tests slmp_tcp_client_tests slmp_decoder_tests slmp_retry_policy_tests slmp_read_plan_tests
    slmp_source_tests slmp_dependency_guard PROPERTIES LABELS slmp TIMEOUT 60)
endif()

unset(_slmp_dir)
