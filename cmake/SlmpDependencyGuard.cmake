# cmake -DIEG_SLMP_GATEWAY_DIR=<repo>/gateway -P cmake/SlmpDependencyGuard.cmake
#
# Fails if an SLMP source, header or test includes anything but the C++ standard library, POSIX
# headers and the SLMP module's own headers. Keeps the SLMP codec and TCP client free of any
# external SLMP/MC protocol library and of open62541, libmodbus, Paho MQTT, SQLite and the other
# third-party libraries.

if(NOT IEG_SLMP_GATEWAY_DIR)
  message(FATAL_ERROR "set IEG_SLMP_GATEWAY_DIR")
endif()

# The four non-SLMP project headers the module may use are scanned as well, so they cannot bring a
# third-party include in indirectly.
file(GLOB_RECURSE slmp_files "${IEG_SLMP_GATEWAY_DIR}/include/ieg/slmp/*" "${IEG_SLMP_GATEWAY_DIR}/src/slmp/*"
     "${IEG_SLMP_GATEWAY_DIR}/tests/slmp/*")
list(APPEND slmp_files "${IEG_SLMP_GATEWAY_DIR}/include/ieg/acquisition/acquisition_source.hpp"
     "${IEG_SLMP_GATEWAY_DIR}/include/ieg/domain/telemetry.hpp"
     "${IEG_SLMP_GATEWAY_DIR}/include/ieg/domain/data_quality.hpp" "${IEG_SLMP_GATEWAY_DIR}/src/common/backoff.hpp")
if(NOT slmp_files)
  message(FATAL_ERROR "no SLMP files found under ${IEG_SLMP_GATEWAY_DIR}")
endif()

# Project headers the SLMP module may include: its own, and four header-only std-only headers.
set(allowed_quoted
    "^(ieg/slmp/|slmp/|ieg/acquisition/acquisition_source\\.hpp$|ieg/domain/telemetry\\.hpp$|ieg/domain/data_quality\\.hpp$|common/backoff\\.hpp$)")
# System headers: the standard library (no extension) and the POSIX socket API.
set(allowed_angle
    "^([a-z_]+|arpa/inet\\.h|netdb\\.h|netinet/in\\.h|netinet/tcp\\.h|poll\\.h|sys/socket\\.h|unistd\\.h)$")

set(violations "")
foreach(file IN LISTS slmp_files)
  file(STRINGS "${file}" includes REGEX "^[ \t]*#[ \t]*include[ \t]*[<\"]")
  foreach(line IN LISTS includes)
    # Copy the capture first: the nested MATCHES below overwrites CMAKE_MATCH_1.
    if(line MATCHES "#[ \t]*include[ \t]*\"([^\"]+)\"")
      set(header "${CMAKE_MATCH_1}")
      if(NOT header MATCHES "${allowed_quoted}")
        string(APPEND violations "\n  ${file}: \"${header}\"")
      endif()
    elseif(line MATCHES "#[ \t]*include[ \t]*<([^>]+)>")
      set(header "${CMAKE_MATCH_1}")
      if(NOT header MATCHES "${allowed_angle}")
        string(APPEND violations "\n  ${file}: <${header}>")
      endif()
    endif()
  endforeach()
endforeach()

list(LENGTH slmp_files count)
if(violations)
  message(FATAL_ERROR "SLMP dependency guard: disallowed includes:${violations}")
endif()
message(STATUS "SLMP dependency guard: ${count} files, only standard/POSIX/SLMP includes")
