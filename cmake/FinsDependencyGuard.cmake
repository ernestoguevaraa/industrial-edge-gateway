# cmake -DIEG_FINS_GATEWAY_DIR=<repo>/gateway -P cmake/FinsDependencyGuard.cmake
#
# Fails if a FINS source, header or test includes anything but the C++ standard library, POSIX
# headers and the FINS module's own headers. Keeps the FINS protocol encoder, decoder and UDP
# client free of open62541, libmodbus, Paho MQTT, SQLite and the other third-party libraries.

if(NOT IEG_FINS_GATEWAY_DIR)
  message(FATAL_ERROR "set IEG_FINS_GATEWAY_DIR")
endif()

# The four non-FINS project headers the module may use are scanned as well, so they cannot
# bring a third-party include in indirectly.
file(GLOB_RECURSE fins_files "${IEG_FINS_GATEWAY_DIR}/include/ieg/fins/*" "${IEG_FINS_GATEWAY_DIR}/src/fins/*"
     "${IEG_FINS_GATEWAY_DIR}/tests/fins/*")
list(APPEND fins_files "${IEG_FINS_GATEWAY_DIR}/include/ieg/acquisition/acquisition_source.hpp"
     "${IEG_FINS_GATEWAY_DIR}/include/ieg/domain/telemetry.hpp"
     "${IEG_FINS_GATEWAY_DIR}/include/ieg/domain/data_quality.hpp" "${IEG_FINS_GATEWAY_DIR}/src/common/backoff.hpp")
if(NOT fins_files)
  message(FATAL_ERROR "no FINS files found under ${IEG_FINS_GATEWAY_DIR}")
endif()

# Project headers the FINS module may include: its own, and four header-only std-only headers.
set(allowed_quoted "^(ieg/fins/|fins/|ieg/acquisition/acquisition_source\\.hpp$|ieg/domain/telemetry\\.hpp$|ieg/domain/data_quality\\.hpp$|common/backoff\\.hpp$)")
# System headers: the standard library (no extension) and the POSIX socket API.
set(allowed_angle "^([a-z_]+|arpa/inet\\.h|netdb\\.h|netinet/in\\.h|poll\\.h|sys/socket\\.h|unistd\\.h)$")

set(violations "")
foreach(file IN LISTS fins_files)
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

list(LENGTH fins_files count)
if(violations)
  message(FATAL_ERROR "FINS dependency guard: disallowed includes:${violations}")
endif()
message(STATUS "FINS dependency guard: ${count} files, only standard/POSIX/FINS includes")
