# libcurl, built as a static library from the pinned release tarball, with
# only what an S3 client needs: HTTP and HTTPS over HTTP/1.1, no cookies, no
# netrc, no compression, no other protocols, no optional libraries.
#
# The tarball's SHA-256 below was computed by us over a download whose PGP
# signature (curl-8.23.0.tar.xz.asc from curl.se/download) verified against
# Daniel Stenberg's key (RSA 27EDEAF22F3ABCEB50DB9A125CC908FDB71E12C2, from
# daniel.haxx.se/mykey.asc). curl.se's release page lists the archive and its
# signature but publishes no checksum, so the signature is the project's own
# word and this hash pins exactly the file that passed it.
#
# TLS is the system's: OpenSSL on Linux (headers and library from the machine,
# found by find_package). Other systems, for their ports:
#   Windows (MinGW or MSVC): set CURL_USE_SCHANNEL ON and CURL_USE_OPENSSL OFF
#     below; Schannel uses the Windows certificate store, and Windows adds the
#     system library ws2_32 (curl's CMake already links it) and crypt32.
#   macOS: current curl no longer has Secure Transport, so it uses OpenSSL here too: built from source (cmake/openssl.cmake) and linked in
#     statically, so the program needs no OpenSSL file on a person's Mac. Trust is the Mac's own, through Apple SecTrust (named below).
include(FetchContent)

set(JD_CURL_VERSION 8.23.0)
FetchContent_Declare(libcurl_src
  URL https://curl.se/download/curl-${JD_CURL_VERSION}.tar.xz
  URL_HASH SHA256=8dadd7d2536a314f982ad05a651b713f426bf7d02cc2c76cffb9796f2218e6c5
  DOWNLOAD_DIR ${JD_DEPS_CACHE}
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)

set(BUILD_CURL_EXE OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_STATIC_LIBS ON CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(BUILD_LIBCURL_DOCS OFF CACHE BOOL "" FORCE)
set(BUILD_MISC_DOCS OFF CACHE BOOL "" FORCE)
set(ENABLE_CURL_MANUAL OFF CACHE BOOL "" FORCE)
set(CURL_ENABLE_EXPORT_TARGET OFF CACHE BOOL "" FORCE)
set(CURL_DISABLE_INSTALL ON CACHE BOOL "" FORCE)
# Every protocol but HTTP and HTTPS is left out (curl 8.23 has no HTTP_ONLY switch).
foreach(_p DICT FILE FTP GOPHER IMAP LDAP MQTT POP3 RTSP SMTP TELNET TFTP IPFS WEBSOCKETS)
  set(CURL_DISABLE_${_p} ON CACHE BOOL "" FORCE)
endforeach()
set(CURL_DISABLE_COOKIES ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_PROGRESS_METER ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_NETRC ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_ALTSVC ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_HSTS ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_AWS ON CACHE BOOL "" FORCE)      # we sign requests ourselves
set(CURL_DISABLE_DOH ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_MIME ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_FORM_API ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_NTLM ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_KERBEROS_AUTH ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_NEGOTIATE_AUTH ON CACHE BOOL "" FORCE)
set(CURL_DISABLE_DIGEST_AUTH ON CACHE BOOL "" FORCE)
set(CURL_USE_LIBPSL OFF CACHE BOOL "" FORCE)
set(USE_NGHTTP2 OFF CACHE BOOL "" FORCE)          # HTTP/1.1 only
set(USE_LIBIDN2 OFF CACHE BOOL "" FORCE)
set(CURL_ZLIB OFF CACHE STRING "" FORCE)
set(CURL_BROTLI OFF CACHE STRING "" FORCE)
set(CURL_ZSTD OFF CACHE STRING "" FORCE)
set(CURL_USE_LIBSSH2 OFF CACHE BOOL "" FORCE)
set(CURL_USE_LIBSSH OFF CACHE BOOL "" FORCE)
set(CURL_USE_GSSAPI OFF CACHE BOOL "" FORCE)
set(ENABLE_ARES OFF CACHE BOOL "" FORCE)
if(WIN32)
  set(CURL_USE_SCHANNEL ON CACHE BOOL "" FORCE)
  set(CURL_USE_OPENSSL OFF CACHE BOOL "" FORCE)
else()
  set(CURL_USE_OPENSSL ON CACHE BOOL "" FORCE)
endif()
if(APPLE)
  # The Mac's own trust settings decide, as Windows' (Schannel) and Linux's (the system store) do: curl's Apple SecTrust support (OpenSSL still
  # speaks TLS; when its own check finds no trusted root, curl asks the system's SecTrustEvaluateWithError, which follows the keychains' roots and
  # whatever a person or an administrator marked as trusted or not trusted, and checks the host name against the certificate). No certificate file
  # or folder is built in, so OpenSSL's own check never succeeds from one and the system's answer is the only way to trust a server (curl never
  # asks OpenSSL for its default locations unless built with CURL_CA_FALLBACK, which is off). The engine sets CURLSSLOPT_NATIVE_CA (engine/http.cpp).
  set(USE_APPLE_SECTRUST ON CACHE BOOL "" FORCE)
  set(CURL_CA_BUNDLE none CACHE STRING "" FORCE)
  set(CURL_CA_PATH none CACHE STRING "" FORCE)
endif()

FetchContent_MakeAvailable(libcurl_src)
