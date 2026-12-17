# Host fixtures use assert for both setup and checks, including optimized builds.
add_compile_options(-UNDEBUG)

# Keep standalone test binaries at their existing build-tree paths.
if(NOT DEFINED CMAKE_RUNTIME_OUTPUT_DIRECTORY)
  set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
endif()

function(flova_test name)
  set(target flova-${name}-test)
  string(REPLACE "-" "_" file "${name}")
  add_executable(${target} test_flova_${file}.cpp)
  target_link_libraries(${target} PRIVATE flova-core)
  if(ARGN)
    target_include_directories(${target} PRIVATE ${ARGN})
  endif()
  add_test(NAME ${target} COMMAND ${target})
endfunction()

set(arduino ${PROJECT_SOURCE_DIR}/packages/flova-arduino/include)
set(esp32 ${PROJECT_SOURCE_DIR}/packages/flova-esp32/include)
set(esp8266 ${PROJECT_SOURCE_DIR}/packages/flova-esp8266/include)

flova_test(core)
flova_test(timer)
flova_test(link-payload)
flova_test(compact-runtime)
flova_test(device-link arduino-shim ${esp8266} ${arduino})
flova_test(configuration ${arduino} ${esp32})
flova_test(runtime-services ${arduino})
flova_test(lifecycle arduino-shim ${arduino})
flova_test(wifi-recovery ${arduino})
flova_test(esp8266-ota-writer ${esp8266})
flova_test(tls-memory ${esp8266})

flova_test(linux-transport ${arduino})
target_link_libraries(flova-linux-transport-test PRIVATE flova-linux)
set_property(TARGET flova-linux-transport-test APPEND_STRING PROPERTY LINK_FLAGS
  " -Wl,--wrap=getaddrinfo,--wrap=connect,--wrap=SSL_connect,--wrap=SSL_shutdown,--wrap=SSL_get_error,--wrap=SSL_read")
set_tests_properties(flova-linux-transport-test PROPERTIES TIMEOUT 10)

flova_test(linux)
target_link_libraries(flova-linux-test PRIVATE flova-linux "-Wl,--wrap=fsync" "-Wl,--wrap=rename")
file(MAKE_DIRECTORY "${CMAKE_SOURCE_DIR}/../tmp")
set_tests_properties(flova-linux-test PROPERTIES ENVIRONMENT "TMPDIR=${CMAKE_SOURCE_DIR}/../tmp")

# These options change the compiled API, so each mode needs its own binary.
foreach(mode IN ITEMS production development)
  set(target flova-provisioning-security-${mode}-test)
  add_executable(${target} test_flova_provisioning_security.cpp)
  target_include_directories(${target} PRIVATE ${PROJECT_SOURCE_DIR}/packages/flova-arduino/include)
  if(mode STREQUAL "development")
    target_compile_definitions(${target} PRIVATE FLOVA_ALLOW_UNAUTHENTICATED_PROVISIONING=1)
  endif()
  add_test(NAME ${target} COMMAND ${target})
endforeach()

function(add_flova_logging_test target)
  add_executable(${target} test_flova_logging.cpp)
  target_include_directories(${target} PRIVATE
    ${PROJECT_SOURCE_DIR}/packages/flova-embedded-sdk/include ${PROJECT_SOURCE_DIR}/packages/flova-arduino/include)
  add_test(NAME ${target} COMMAND ${target})
endfunction()

add_flova_logging_test(flova-logging-default-test)
add_flova_logging_test(flova-logging-all-test)
target_compile_definitions(flova-logging-all-test PRIVATE FLOVA_LOG_LEVEL=FLOVA_LOG_LEVEL_TRACE)
add_flova_logging_test(flova-logging-disabled-test)
target_compile_definitions(flova-logging-disabled-test PRIVATE FLOVA_LOGGING_ENABLED=0)
