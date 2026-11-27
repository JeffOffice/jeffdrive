cmake_minimum_required(VERSION 3.21)
project(JeffDrive VERSION 0.0.1 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 99)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

include(cmake/libsodium.cmake)

add_library(jdengine STATIC
  engine/cutter.cpp
  engine/fingerprint.cpp
  engine/filestore.cpp
  engine/folderstore.cpp
  engine/drivestate.cpp
  engine/journal.cpp
  engine/pack.cpp
  engine/pieceindex.cpp)
if(WIN32)
  target_sources(jdengine PRIVATE engine/platform_win.cpp)
else()
  target_sources(jdengine PRIVATE engine/platform_posix.cpp)
endif()
target_include_directories(jdengine PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/engine)
target_link_libraries(jdengine PUBLIC jdsodium)
if(MSVC)
  target_compile_options(jdengine PRIVATE /W4)
else()
  target_compile_options(jdengine PRIVATE -Wall -Wextra)
endif()

enable_testing()
add_executable(jdtests
  tests/main.cpp
  tests/fingerprint_test.cpp
  tests/store_test.cpp
  tests/cutter_test.cpp
  tests/pack_test.cpp
  tests/filestore_test.cpp
  tests/journal_test.cpp
  tests/drivestate_test.cpp)
target_link_libraries(jdtests PRIVATE jdengine)
target_compile_definitions(jdtests PRIVATE
  JD_TEST_TMP="${CMAKE_BINARY_DIR}/testtmp")
if(MSVC)
  target_compile_options(jdtests PRIVATE /W4)
else()
  target_compile_options(jdtests PRIVATE -Wall -Wextra)
endif()
add_test(NAME jdtests COMMAND jdtests)
