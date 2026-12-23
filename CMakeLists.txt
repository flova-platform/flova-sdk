cmake_minimum_required(VERSION 3.10)
project(flova_sdk_core VERSION 3.0.1 LANGUAGES C CXX)
include(GNUInstallDirs)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
include(CTest)

add_library(flova-core INTERFACE)
set_target_properties(flova-core PROPERTIES EXPORT_NAME Core)
target_include_directories(flova-core INTERFACE
  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/packages/flova-embedded-sdk/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_compile_options(flova-core INTERFACE
  $<BUILD_INTERFACE:-Wall -Wextra -fno-exceptions -fno-rtti>)
target_compile_definitions(flova-core INTERFACE
  FLOVA_DATASTREAM_CAPACITY=64 FLOVA_PARAMETER_CAPACITY=8
  FLOVA_COMMAND_DEDUP_CAPACITY=16
)

install(TARGETS flova-core EXPORT FlovaCoreTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY packages/flova-embedded-sdk/include/
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT FlovaCoreTargets
  FILE FlovaCoreTargets.cmake
  NAMESPACE Flova::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/FlovaCore)

add_subdirectory(packages/flova-linux)

add_executable(flova-custom-board examples/board-port-basic/src/main.cpp)
target_link_libraries(flova-custom-board PRIVATE flova-core)

add_executable(flova-linux-example examples/linux-device/main.cpp)
target_link_libraries(flova-linux-example PRIVATE flova-linux)

if(BUILD_TESTING)
  add_subdirectory(test/host)
endif()
