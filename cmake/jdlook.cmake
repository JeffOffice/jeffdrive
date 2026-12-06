# The JeffOffice look, as a static library `jdlook`: the theme, style sheet,
# colors, sidebar window (File screen), and message boxes of the JeffOffice
# apps, compiled unmodified from one pinned commit of the JeffOffice source.
# Only the files named below are compiled; the rest of that source (and its
# heavy libraries) is never built.
#
# Where the source comes from:
#   JD_JEFFOFFICE_DIR  a folder holding that commit's files (a checkout, or the
#                      output of `git archive`); then nothing is downloaded.
#   (empty)            the commit below is fetched from GitHub with git, which
#                      checks the commit's SHA, into the build folder.
# Needs Qt 6 Core, Gui, Widgets, Svg, and Network; the caller has found them.
include(FetchContent)

set(JD_JEFFOFFICE_SHA 6c5cd3871e07de557a63133787b0428964d36690)
set(JD_JEFFOFFICE_DIR "" CACHE PATH "A folder with the JeffOffice source at commit ${JD_JEFFOFFICE_SHA} (empty: fetch it)")

if(JD_JEFFOFFICE_DIR)
  file(TO_CMAKE_PATH "${JD_JEFFOFFICE_DIR}" JD_JEFFOFFICE_DIR)   # (forward slashes, whoever passed it)
endif()
if(NOT JD_JEFFOFFICE_DIR)
  FetchContent_Declare(jeffoffice_src
    GIT_REPOSITORY https://github.com/JeffOffice/jeffoffice
    GIT_TAG ${JD_JEFFOFFICE_SHA}
    GIT_SHALLOW FALSE
    SOURCE_SUBDIR no-cmake-here)   # (its own CMakeLists.txt is not used)
  FetchContent_MakeAvailable(jeffoffice_src)
  set(JD_JO ${jeffoffice_src_SOURCE_DIR})
else()
  set(JD_JO ${JD_JEFFOFFICE_DIR})
endif()
if(NOT EXISTS ${JD_JO}/libs/shell/app/theme.cpp)
  message(FATAL_ERROR "JD_JEFFOFFICE_DIR (${JD_JO}) does not hold the JeffOffice source")
endif()

# The program's version, as the sidebar shows it: the same generated file the
# JeffOffice build makes, filled in with JeffDrive's own version.
configure_file(${JD_JO}/libs/base/core/version.cpp.in ${CMAKE_BINARY_DIR}/generated/version.cpp @ONLY)

add_library(jdlook STATIC
  ${JD_JO}/libs/base/core/appinfo.cpp
  ${JD_JO}/libs/base/core/datafolder.cpp
  ${JD_JO}/libs/base/core/remotepath.cpp
  ${JD_JO}/libs/base/core/syslocale.cpp
  ${CMAKE_BINARY_DIR}/generated/version.cpp
  ${JD_JO}/libs/shell/app/filescreen.cpp
  ${JD_JO}/libs/shell/app/filescreenparts.cpp
  ${JD_JO}/libs/shell/app/i18n.cpp
  ${JD_JO}/libs/shell/app/icons.cpp
  ${JD_JO}/libs/shell/app/netspy.cpp
  ${JD_JO}/libs/shell/app/settings.cpp
  ${JD_JO}/libs/shell/app/shutdown.cpp
  ${JD_JO}/libs/shell/app/theme.cpp
  ${JD_JO}/libs/shell/app/uistyle.cpp
  # the update check, as JeffOffice has it (its one dependency on the JeffOffice windows is answered by cmake/appwindow_seam.cpp):
  ${JD_JO}/libs/shell/app/updater.cpp
  ${CMAKE_CURRENT_LIST_DIR}/appwindow_seam.cpp
  # icons.cpp draws shape icons (shapeIcon), which pulls in the shape tables:
  ${JD_JO}/libs/draw/render/shapes.cpp
  ${JD_JO}/libs/draw/core/presetgeom.cpp
  ${JD_JO}/libs/draw/core/guideevaluator.cpp)
target_include_directories(jdlook PUBLIC
  ${JD_JO}/libs/shell ${JD_JO}/libs/base ${JD_JO}/libs/draw ${JD_JO}/libs/text)
# (the headers name JO_COMMON_EXPORT; on Windows a static library needs the
# same value on both sides)
target_compile_definitions(jdlook PUBLIC JO_COMMON_BUILD)
target_link_libraries(jdlook PUBLIC Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Svg Qt6::Network)
set_target_properties(jdlook PROPERTIES AUTOMOC ON)
# (third-party code: no warnings of ours)
if(NOT MSVC)
  target_compile_options(jdlook PRIVATE -w)
endif()

# The line icons (Lucide, ISC license: ${JD_JO}/resources/icons/LICENSE.txt)
# the app uses, taken from the same source and found as ":/icons/<name>.svg".
set(JD_ICONS refresh-cw history trash-2 calendar-clock download share-2 settings info power)
set(_files)
foreach(_n ${JD_ICONS})
  set(_f ${JD_JO}/resources/icons/${_n}.svg)
  if(NOT EXISTS ${_f})
    message(FATAL_ERROR "JeffOffice has no icon ${_n}")
  endif()
  set_source_files_properties(${_f} PROPERTIES QT_RESOURCE_ALIAS ${_n}.svg)
  list(APPEND _files ${_f})
endforeach()
qt_add_resources(jdlook jdicons PREFIX "/icons" FILES ${_files})
