cmake_minimum_required(VERSION 3.21)
# macOS 13 is the oldest system JeffDrive supports (the Info.plist says so too); a build that is given no target gets it, and the packaging
# checks fail on any program or library that needs a newer one. (Before project(), where the compiler flags are decided.)
if(APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
  set(CMAKE_OSX_DEPLOYMENT_TARGET 13.0 CACHE STRING "Oldest macOS the program runs on")
endif()
project(JeffDrive VERSION 0.0.1 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 99)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Packaged programs must not carry this machine's folders in their file names (__FILE__, asserts): the later map wins, so the build folder
# (which may sit inside the source folder) is listed after it.
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang" AND NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
  add_compile_options(-ffile-prefix-map=${CMAKE_SOURCE_DIR}=. -ffile-prefix-map=${CMAKE_BINARY_DIR}=_build)
endif()

# Where downloaded source tarballs are kept between builds (each is checked
# against its pinned SHA-256 whenever it is used). With the tarballs here, a
# build needs no network. Set JD_DEPS_CACHE in the environment to share one
# folder between checkouts.
if(DEFINED ENV{JD_DEPS_CACHE})
  set(JD_DEPS_CACHE "$ENV{JD_DEPS_CACHE}")
else()
  set(JD_DEPS_CACHE ${CMAKE_CURRENT_SOURCE_DIR}/build/deps-cache)
endif()
# (forward slashes: a Windows path with backslashes would be parsed as escapes in the generated download projects)
file(TO_CMAKE_PATH "${JD_DEPS_CACHE}" JD_DEPS_CACHE)
# macOS: a Mac has no OpenSSL of its own, so the program takes OpenSSL's static libraries into itself: built from the pinned source for the
# deployment target (cmake/openssl.cmake), never Homebrew's, which is built for the machine's own system. libcurl's find_package and the
# engine's below read the same variables, so both link the one copy. -DJD_OPENSSL_SYSTEM=ON uses the machine's instead (a developer build; the
# packaging checks refuse a program made so).
if(APPLE)
  option(JD_OPENSSL_SYSTEM "DEVELOPER ONLY: link the machine's own OpenSSL on macOS (such a program cannot be packaged)" OFF)
  if(NOT JD_OPENSSL_SYSTEM)
    include(cmake/openssl.cmake)
  endif()
endif()
include(cmake/libsodium.cmake)
include(cmake/libcurl.cmake)

add_library(driveengine STATIC
  engine/checkpoint.cpp
  engine/connection.cpp
  engine/connectiontuner.cpp
  engine/cutter.cpp
  engine/crypto.cpp
  engine/asidename.cpp
  engine/device.cpp
  engine/drivekey.cpp
  engine/fingerprint.cpp
  engine/filestore.cpp
  engine/folderpolicy.cpp
  engine/freedindex.cpp
  engine/http.cpp
  engine/folderstore.cpp
  engine/history.cpp
  engine/drivestate.cpp
  engine/export.cpp
  engine/journal.cpp
  engine/leaveout.cpp
  engine/nameclash.cpp
  engine/pack.cpp
  engine/renamepair.cpp
  engine/pieceindex.cpp
  engine/pollschedule.cpp
  engine/ratelimit.cpp
  engine/policy.cpp
  engine/protocol.cpp
  engine/cleanplan.cpp
  engine/cleanread.cpp
  engine/cleaner.cpp
  engine/gcguard.cpp
  engine/hold.cpp
  engine/servicetime.cpp
  engine/roster.cpp
  engine/s3store.cpp
  engine/straggler.cpp
  engine/partupload.cpp
  engine/share.cpp
  engine/buckettest.cpp
  engine/sigv4.cpp
  engine/transferpool.cpp
  engine/syncrunner.cpp
  engine/watcher.cpp)
if(WIN32)
  target_sources(driveengine PRIVATE engine/platform_win.cpp)
else()
  target_sources(driveengine PRIVATE engine/platform_posix.cpp)
endif()
# The native folder watcher of each system; the others use the scanning one.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_sources(driveengine PRIVATE engine/watcher_linux.cpp)
else()
  target_sources(driveengine PRIVATE engine/watcher_other.cpp)
endif()
target_include_directories(driveengine PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/engine)
target_link_libraries(driveengine PUBLIC drivesodium PRIVATE CURL::libcurl)
if(NOT WIN32)
  # (the same OpenSSL libcurl uses: the connection's agreed group and cipher are read from it. libcurl's own find_package reads the same
  # cache variables (OPENSSL_ROOT_DIR and the like, set by cmake/openssl.cmake on macOS), so both find one copy; and the engine checks the two
  # versions agree at run time before it reads anything. Windows uses Schannel: no OpenSSL is looked for, linked, or included there.)
  find_package(OpenSSL REQUIRED)
  if(APPLE AND NOT JD_OPENSSL_SYSTEM AND NOT OPENSSL_INCLUDE_DIR MATCHES "^${OPENSSL_ROOT_DIR}/")
    message(FATAL_ERROR "OpenSSL was found at ${OPENSSL_INCLUDE_DIR}, not in ${OPENSSL_ROOT_DIR} (cmake/openssl.cmake)")
  endif()
  target_link_libraries(driveengine PRIVATE OpenSSL::SSL)
  target_compile_definitions(driveengine PRIVATE JD_TLS_OPENSSL)
endif()
if(MSVC)
  target_compile_options(driveengine PRIVATE /W4)
else()
  target_compile_options(driveengine PRIVATE -Wall -Wextra)
endif()

# The logic of the export program, apart from its main(), so the tests can run it.
add_library(drivexportcli STATIC tools/drivexport_cli.cpp)
target_include_directories(drivexportcli PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/tools)
target_link_libraries(drivexportcli PUBLIC driveengine)
if(MSVC)
  target_compile_options(drivexportcli PRIVATE /W4)
else()
  target_compile_options(drivexportcli PRIVATE -Wall -Wextra)
endif()

enable_testing()
add_executable(drivetests
  tests/main.cpp
  tests/fingerprint_test.cpp
  tests/crypto_test.cpp
  tests/drivekey_test.cpp
  tests/store_test.cpp
  tests/cutter_test.cpp
  tests/pack_test.cpp
  tests/filestore_test.cpp
  tests/sealed_pack_test.cpp
  tests/journal_test.cpp
  tests/policy_test.cpp
  tests/protocol_test.cpp
  tests/stamp_device_test.cpp
  tests/cleanplan_test.cpp
  tests/cleanplan_oracle_test.cpp
  tests/cleanread_test.cpp
  tests/gcguard_test.cpp
  tests/cleaner_test.cpp
  tests/cleanrun_test.cpp
  tests/gcreaders_test.cpp
  tests/hold_test.cpp
  tests/servicetime_test.cpp
  tests/roster_test.cpp
  tests/drivestate_test.cpp
  tests/device_test.cpp
  tests/enc_device_test.cpp
  tests/sync_test.cpp
  tests/stale_delete_test.cpp
  tests/stale_put_test.cpp
  tests/empty_folder_test.cpp
  tests/sigv4_test.cpp
  tests/s3store_test.cpp
  tests/partupload_test.cpp
  tests/share_test.cpp
  tests/buckettest_test.cpp
  tests/http_test.cpp
  tests/connection_test.cpp
  tests/sim_test.cpp
  tests/idle_test.cpp
  tests/startup_test.cpp
  tests/checkpoint_test.cpp
  tests/history_test.cpp
  tests/platform_test.cpp
  tests/leaveout_test.cpp
  tests/folderpolicy_test.cpp
  tests/rename_pair_test.cpp
  tests/rename_follow_test.cpp
  tests/own_rename_test.cpp
  tests/move_online_test.cpp
  tests/freedindex_test.cpp
  tests/free_fold_test.cpp
  tests/index_reconcile_test.cpp
  tests/unsure_test.cpp
  tests/hydrate_test.cpp
  tests/delete_online_test.cpp
  tests/restore_online_test.cpp
  tests/restore_day_online_test.cpp
  tests/online_pull_test.cpp
  tests/nameclash_test.cpp
  tests/export_test.cpp
  tests/drivexport_test.cpp
  tests/pollschedule_test.cpp
  tests/watcher_test.cpp
  tests/syncrunner_test.cpp
  tests/transfer_test.cpp
  tests/connections_test.cpp
  tests/speedline_test.cpp
  tests/getstats_test.cpp
  tests/putstats_test.cpp
  tests/sim/sim.cpp)
target_include_directories(drivetests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
target_link_libraries(drivetests PRIVATE driveengine drivexportcli)
target_compile_definitions(drivetests PRIVATE
  JD_TEST_BASE="${CMAKE_BINARY_DIR}/testtmp")
if(MSVC)
  target_compile_options(drivetests PRIVATE /W4)
else()
  target_compile_options(drivetests PRIVATE -Wall -Wextra)
endif()
add_test(NAME drivetests COMMAND drivetests)

# The random simulation as a program of its own: tools/sim.sh runs it for
# many seeds. Built by default, but not part of drivetests.
add_executable(drivesim tests/sim/main.cpp tests/sim/sim.cpp)
target_include_directories(drivesim PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
target_link_libraries(drivesim PRIVATE driveengine)
if(MSVC)
  target_compile_options(drivesim PRIVATE /W4)
else()
  target_compile_options(drivesim PRIVATE -Wall -Wextra)
endif()

# The conformance program for a real bucket: tools/bucket-test.sh runs it.
add_executable(drivebucket tests/drivebucket.cpp tests/bucket_speed.cpp)
target_include_directories(drivebucket PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
target_link_libraries(drivebucket PRIVATE driveengine)
if(MSVC)
  target_compile_options(drivebucket PRIVATE /W4)
else()
  target_compile_options(drivebucket PRIVATE -Wall -Wextra)
endif()

# The export program: writes a drive's files to a folder from the bucket alone (engine only, no Qt).
add_executable(drivexport tools/drivexport.cpp)
target_link_libraries(drivexport PRIVATE drivexportcli)
if(MSVC)
  target_compile_options(drivexport PRIVATE /W4)
else()
  target_compile_options(drivexport PRIVATE -Wall -Wextra)
endif()

# macOS: Qt 6.8's OpenGL finder adds "-framework AGL", which a newer SDK no longer has (nothing here uses AGL; it is OpenGL's old window-system layer),
# so the link fails there. Naming OpenGL in its place keeps the finder from asking for AGL.
if(APPLE)
  set(_sdk "${CMAKE_OSX_SYSROOT}")
  if(NOT _sdk)
    execute_process(COMMAND xcrun --show-sdk-path OUTPUT_VARIABLE _sdk OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  endif()
  if(_sdk AND NOT EXISTS ${_sdk}/System/Library/Frameworks/AGL.framework)
    set(WrapOpenGL_AGL "-framework OpenGL" CACHE STRING "AGL is not in this SDK" FORCE)
  endif()
endif()

# DEVELOPER ONLY, for tools/sim_comeback_plant.sh: an engine without the rules that stop a deleted file from coming back after a computer
# lost its records (the planted bug the promise "no-comeback" must catch). Never on in a real build.
option(JD_PLANT_NO_COMEBACK "TEST ONLY: build the engine without the deleted-file-comes-back rules" OFF)
if(JD_PLANT_NO_COMEBACK)
  target_compile_definitions(driveengine PRIVATE JD_PLANT_NO_COMEBACK)
endif()

# The desktop app (Qt 6). It is built when Qt 6 is found; the engine above
# needs no Qt, so -DJD_BUILD_APP=OFF (or no Qt installed) builds only that.
find_package(Qt6 QUIET COMPONENTS Core Gui Widgets PrintSupport Svg Network Test OPTIONAL_COMPONENTS DBus)
option(JD_RELEASE_BUILD "A release build: refused while the About page still has notices pending" OFF)
option(JD_BUILD_APP "Build the desktop app (needs Qt 6)" ${Qt6_FOUND})
if(JD_BUILD_APP)
  find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets PrintSupport Svg Network Test OPTIONAL_COMPONENTS DBus)
  qt_standard_project_setup()
  include(cmake/jdlook.cmake)
  add_subdirectory(app)
endif()
