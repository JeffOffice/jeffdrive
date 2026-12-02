# libsodium, built as a static library from the pinned release tarball.
# We write no hash or cipher code of our own. Only the portable C code is
# built (no assembly, no CPU-specific variants), which is plenty fast for
# SHA-256 now and keeps the same file working on Linux, Windows (MinGW), and
# macOS. The tarball was checked against the project's published signature
# (minisign, against the key published on doc.libsodium.org); the SHA-256
# below is of that verified tarball.
include(FetchContent)

set(JD_SODIUM_VERSION 1.0.22)
FetchContent_Declare(libsodium_src
  URL https://download.libsodium.org/libsodium/releases/libsodium-${JD_SODIUM_VERSION}.tar.gz
  URL_HASH SHA256=adbdd8f16149e81ac6078a03aca6fc03b592b89ef7b5ed83841c086191be3349
  DOWNLOAD_DIR ${JD_DEPS_CACHE}
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(libsodium_src)   # no CMakeLists in it: only unpacks

set(_s ${libsodium_src_SOURCE_DIR}/src/libsodium)

# The release ships version.h as a template; fill it in.
string(REPLACE "." ";" _v ${JD_SODIUM_VERSION})
list(GET _v 0 SODIUM_VERSION_MAJOR_)
list(GET _v 1 SODIUM_VERSION_MINOR_)
set(SODIUM_VERSION_STRING ${JD_SODIUM_VERSION})
set(SODIUM_LIBRARY_VERSION_MAJOR 28)
set(SODIUM_LIBRARY_VERSION_MINOR 0)
set(SODIUM_LIBRARY_MINIMAL_DEF "")
set(_gen ${CMAKE_BINARY_DIR}/libsodium-gen/sodium)
file(READ ${_s}/include/sodium/version.h.in _vh)
string(REPLACE "@VERSION@" "${JD_SODIUM_VERSION}" _vh "${_vh}")
string(REPLACE "@SODIUM_LIBRARY_VERSION_MAJOR@" "${SODIUM_LIBRARY_VERSION_MAJOR}" _vh "${_vh}")
string(REPLACE "@SODIUM_LIBRARY_VERSION_MINOR@" "${SODIUM_LIBRARY_VERSION_MINOR}" _vh "${_vh}")
string(REPLACE "@SODIUM_LIBRARY_MINIMAL_DEF@" "" _vh "${_vh}")
file(WRITE ${_gen}/version.h "${_vh}")

file(GLOB_RECURSE _srcs CONFIGURE_DEPENDS ${_s}/*.c)
add_library(drivesodium STATIC ${_srcs})
target_include_directories(drivesodium
  PUBLIC  ${_s}/include ${CMAKE_BINARY_DIR}/libsodium-gen
  PRIVATE ${_s}/include/sodium ${_gen})
target_compile_definitions(drivesodium PUBLIC SODIUM_STATIC)
target_compile_definitions(drivesodium PRIVATE CONFIGURED=1)
set_target_properties(drivesodium PROPERTIES C_VISIBILITY_PRESET default)
if(WIN32)
  # randombytes calls RtlGenRandom (SystemFunction036), which lives in advapi32. (The sources ask for it
  # with a #pragma comment, which MinGW ignores.)
  target_link_libraries(drivesodium PUBLIC advapi32)
endif()
if(NOT MSVC)
  # Optimized even in Debug builds: SHA-256 at -O0 would make every test slow.
  target_compile_options(drivesodium PRIVATE -O2 -w)
else()
  target_compile_options(drivesodium PRIVATE /w)
endif()
