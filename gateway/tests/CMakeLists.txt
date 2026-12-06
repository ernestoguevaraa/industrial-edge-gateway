include(GoogleTest)

add_executable(
  gateway_tests
  config/config_loader_test.cpp
  config/fins_config_test.cpp
  config/modbus_config_test.cpp
  config/persistence_config_test.cpp
  core/bounded_queue_test.cpp
  domain/data_quality_test.cpp
  domain/telemetry_json_test.cpp
  common/backoff_test.cpp
  opcua/open62541_client_test.cpp
  acquisition/opcua_source_test.cpp
  opcua/opcua_client_mock_test.cpp
  opcua/status_code_test.cpp
  modbus/decoder_test.cpp
  modbus/libmodbus_client_test.cpp
  modbus/libmodbus_errors_test.cpp
  modbus/modbus_client_test.cpp
  modbus/modbus_tcp_source_server_test.cpp
  modbus/modbus_tcp_source_test.cpp
  modbus/poll_plan_test.cpp
  mqtt/completion_registry_test.cpp
  mqtt/mqtt_publisher_test.cpp
  mqtt/paho_trace_test.cpp
  mqtt/payload_reason_test.cpp
  mqtt/submit_result_test.cpp
  mqtt/topic_test.cpp
  opcua/ua_conversion_test.cpp
  output/publish_result_test.cpp
  output/telemetry_publisher_mock_test.cpp
  persistence/sqlite_message_store_test.cpp
  runtime/fins_runtime_test.cpp
  runtime/gateway_runtime_test.cpp
  runtime/multi_source_runtime_test.cpp
  runtime/opcua_source_runtime_test.cpp
  runtime/persistence_factory_test.cpp
  runtime/store_forward_runtime_test.cpp
  runtime/telemetry_mapping_test.cpp)
# The adapter's private headers (gateway/src) are visible to its unit tests only.
target_include_directories(gateway_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/gateway/src)
target_link_libraries(
  gateway_tests
  PRIVATE gateway_config
          gateway_core
          gateway_acquisition_opcua
          gateway_domain
          gateway_modbus_decoder
          gateway_modbus_source
          gateway_modbus_tcp
          gateway_fins_source
          libmodbus::libmodbus
          gateway_mqtt
          gateway_opcua_api
          gateway_opcua_open62541
          gateway_output_api
          gateway_persistence
          gateway_runtime
          eclipse-paho-mqtt-c::paho-mqtt3a-static
          open62541
          SQLite::SQLite3
          spdlog::spdlog
          GTest::gmock
          GTest::gtest_main)
target_compile_definitions(
  gateway_tests PRIVATE IEG_EXAMPLE_CONFIG_PATH="${PROJECT_SOURCE_DIR}/configs/gateway.example.yaml"
                        IEG_MIXED_EXAMPLE_CONFIG_PATH="${PROJECT_SOURCE_DIR}/configs/gateway.mixed.example.yaml"
                        IEG_FINS_EXAMPLE_CONFIG_PATH="${PROJECT_SOURCE_DIR}/configs/gateway.fins.example.yaml"
                        IEG_FINS_DEMO_CONFIG_PATH="${PROJECT_SOURCE_DIR}/configs/gateway.fins.demo.yaml"
                        IEG_PERSISTENCE_EXAMPLE_CONFIG_PATH="${PROJECT_SOURCE_DIR}/configs/gateway.persistence.example.yaml")
gateway_set_warnings(gateway_tests)

gtest_discover_tests(gateway_tests)

# Real adapters against real external processes, each skipped unless its variable is set:
#  - IEG_SIMULATOR_PYTHON: interpreter with simulator/requirements.txt (OPC UA simulator)
#  - IEG_MOSQUITTO: mosquitto broker binary (MQTT publisher)
#  - both: end-to-end test of the gateway executable
add_executable(
  gateway_integration_tests integration/gateway_end_to_end_test.cpp integration/mqtt_mosquitto_test.cpp
                            integration/open62541_simulator_test.cpp integration/opcua_source_simulator_test.cpp)
target_include_directories(gateway_integration_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(
  gateway_integration_tests PRIVATE gateway_acquisition_opcua gateway_domain gateway_mqtt gateway_opcua_open62541
                                    eclipse-paho-mqtt-c::paho-mqtt3a-static GTest::gtest_main)
target_compile_definitions(gateway_integration_tests PRIVATE IEG_SIMULATOR_DIR="${PROJECT_SOURCE_DIR}/simulator"
                                                             IEG_GATEWAY_BINARY="$<TARGET_FILE:gateway>")
# The end-to-end test runs the real gateway executable.
add_dependencies(gateway_integration_tests gateway)
gateway_set_warnings(gateway_integration_tests)

gtest_discover_tests(gateway_integration_tests PROPERTIES LABELS integration DISCOVERY_TIMEOUT 30)

# Process-level FINS/UDP test: the gateway executable, the Python FINS/UDP PLC simulator
# (fins-simulator/) and a real Mosquitto broker as separate processes
# (scripts/fins/process-integration-test.sh). It needs mosquitto, mosquitto_sub/mosquitto_pub and
# Python >= 3.12 and skips (exit code 77) without them, unless IEG_REQUIRE_INTEGRATION=1 turns a
# missing prerequisite into a failure. Serial: it uses 250 ms FINS timeouts.
add_test(NAME fins_process_integration
         COMMAND bash ${PROJECT_SOURCE_DIR}/scripts/fins/process-integration-test.sh $<TARGET_FILE:gateway>)
set_tests_properties(fins_process_integration PROPERTIES LABELS "integration;fins" SKIP_RETURN_CODE 77
                                                         TIMEOUT 300 RUN_SERIAL TRUE)
