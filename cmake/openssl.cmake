# OpenSSL for macOS, built as static libraries from the pinned release tarball (the version resources/licenses/manifest.json names for macOS).
# A Mac has no OpenSSL of its own, and Homebrew's is built for the system it runs on (its objects need that system's version, not the macOS 13
# JeffDrive promises) and may be missing or another version on the next machine, so the program carries its own, made here:
#   - no-shared (libssl.a and libcrypto.a only), no tests, documentation, or command-line tools, so a build takes about a minute;
#   - made for CMAKE_OSX_DEPLOYMENT_TARGET and the build's one architecture (the install folder's name says all three with the version, so a
#     changed setting makes a new copy and an old copy is never reused for another);
#   - installed under JD_DEPS_CACHE (the folder of the other dependencies' tarballs, which CI keeps between runs), so it is built once per cache.
# OPENSSLDIR is /etc/ssl: the one folder every Mac and every Linux knows, where the certificates are (/etc/ssl/cert.pem on a Mac; cmake/libcurl.cmake
# names that file). The program never reads a configuration file from it (no-autoload-config): its behavior must not depend on one on a person's Mac.
# The tarball is the project's own release asset (github.com/openssl/openssl/releases), its SHA-256 the one published beside it (the .sha256 file).
# Sets OPENSSL_ROOT_DIR and OPENSSL_USE_STATIC_LIBS for find_package(OpenSSL) here and in cmake/libcurl.cmake, and stops the configure if that finds
# any other copy. -DJD_OPENSSL_SYSTEM=ON (CMakeLists.txt) skips all of this: a developer build with the machine's own, never one to package.
set(JD_OPENSSL_VERSION 3.5.9)
set(JD_OPENSSL_SHA256 603f5602e2eef00d77fbd429d34dcd5822bb301757a1bc9cdb24c670f1eb859a)

if(CMAKE_OSX_ARCHITECTURES)
  set(_osslArch ${CMAKE_OSX_ARCHITECTURES})
else()
  set(_osslArch ${CMAKE_SYSTEM_PROCESSOR})
endif()
if(_osslArch STREQUAL "arm64")
  set(_osslTarget darwin64-arm64-cc)
elseif(_osslArch STREQUAL "x86_64")
  set(_osslTarget darwin64-x86_64-cc)
else()
  message(FATAL_ERROR "OpenSSL is built for one architecture here (arm64 or x86_64), not '${_osslArch}'; a universal program needs one build of each joined with lipo")
endif()
set(_osslDeploy ${CMAKE_OSX_DEPLOYMENT_TARGET})
set(_osslPrefix ${JD_DEPS_CACHE}/openssl-${JD_OPENSSL_VERSION}-${_osslArch}-macos${_osslDeploy})

if(NOT EXISTS ${_osslPrefix}/.complete)
  set(_osslTar ${JD_DEPS_CACHE}/openssl-${JD_OPENSSL_VERSION}.tar.gz)
  if(NOT EXISTS ${_osslTar})
    message(STATUS "Downloading OpenSSL ${JD_OPENSSL_VERSION}")
    file(DOWNLOAD https://github.com/openssl/openssl/releases/download/openssl-${JD_OPENSSL_VERSION}/openssl-${JD_OPENSSL_VERSION}.tar.gz
      ${_osslTar}.part EXPECTED_HASH SHA256=${JD_OPENSSL_SHA256} STATUS _st SHOW_PROGRESS)
    list(GET _st 0 _code)
    if(NOT _code EQUAL 0)
      file(REMOVE ${_osslTar}.part)
      message(FATAL_ERROR "OpenSSL ${JD_OPENSSL_VERSION} was not downloaded or its SHA-256 differs: ${_st}")
    endif()
    file(RENAME ${_osslTar}.part ${_osslTar})
  else()
    file(SHA256 ${_osslTar} _got)
    if(NOT _got STREQUAL "${JD_OPENSSL_SHA256}")
      message(FATAL_ERROR "${_osslTar} has SHA-256 ${_got}, not ${JD_OPENSSL_SHA256}")
    endif()
  endif()

  message(STATUS "Building OpenSSL ${JD_OPENSSL_VERSION} (${_osslArch}, macOS ${_osslDeploy}) into ${_osslPrefix}")
  set(_osslSrc ${CMAKE_BINARY_DIR}/openssl-src)
  set(_osslLog ${CMAKE_BINARY_DIR}/openssl-build.log)
  file(REMOVE_RECURSE ${_osslSrc} ${_osslPrefix})
  file(MAKE_DIRECTORY ${_osslSrc})
  file(ARCHIVE_EXTRACT INPUT ${_osslTar} DESTINATION ${_osslSrc})
  set(_osslDir ${_osslSrc}/openssl-${JD_OPENSSL_VERSION})
  set(_osslFlags -mmacosx-version-min=${_osslDeploy})
  if(CMAKE_OSX_SYSROOT)
    list(APPEND _osslFlags -isysroot ${CMAKE_OSX_SYSROOT})
  endif()
  find_program(JD_PERL perl REQUIRED)
  find_program(JD_MAKE make REQUIRED)
  set(_osslSteps
    "${JD_PERL}|Configure|${_osslTarget}|no-shared|no-tests|no-docs|no-apps|no-module|no-autoload-config|--prefix=${_osslPrefix}|--openssldir=/etc/ssl|--libdir=lib|${_osslFlags}"
    "${JD_MAKE}|-j8|build_libs"
    "${JD_MAKE}|install_dev")
  # (the C compiler is the build's own, so the objects come from the same clang as the program's)
  foreach(_step IN LISTS _osslSteps)
    string(REPLACE "|" ";" _cmd "${_step}")
    execute_process(COMMAND ${CMAKE_COMMAND} -E env CC=${CMAKE_C_COMPILER} ${_cmd}
      WORKING_DIRECTORY ${_osslDir} OUTPUT_FILE ${_osslLog} ERROR_FILE ${_osslLog} RESULT_VARIABLE _rc)
    if(NOT _rc EQUAL 0)
      file(REMOVE_RECURSE ${_osslPrefix})
      message(FATAL_ERROR "OpenSSL ${JD_OPENSSL_VERSION} failed to build at '${_cmd}' (see ${_osslLog})")
    endif()
  endforeach()
  file(WRITE ${_osslPrefix}/.complete "OpenSSL ${JD_OPENSSL_VERSION} ${_osslArch} macOS ${_osslDeploy}\n")
  file(REMOVE_RECURSE ${_osslSrc})
endif()

set(OPENSSL_ROOT_DIR ${_osslPrefix} CACHE PATH "The OpenSSL JeffDrive links (cmake/openssl.cmake)" FORCE)
set(OPENSSL_USE_STATIC_LIBS ON)
