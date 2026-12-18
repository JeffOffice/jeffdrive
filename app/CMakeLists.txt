# JeffDrive's desktop app: the program, and its tests as a program of their own.
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

add_library(jdapp STATIC
  aboutpage.cpp
  appshell.cpp
  appsettings.cpp
  autostart.cpp
  comebackmodel.cpp
  comebacknotice.cpp
  conflictnotice.cpp
  clipboardguard.cpp
  bucketcheck.cpp
  driveconfig.cpp
  drivedisconnect.cpp
  drivestab.cpp
  drivestore.cpp
  emblembackend.cpp
  emblemmarks.cpp
  exportmodel.cpp
  exportpage.cpp
  historymodel.cpp
  historyscreens.cpp
  look.cpp
  markindex.cpp
  pagekit.cpp
  retentionmodel.cpp
  runnerbridge.cpp
  sharemodel.cpp
  sharepage.cpp
  secretstore.cpp
  secretedit.cpp
  setupscreens.cpp
  setupmodel.cpp
  setupwindow.cpp
  settingspage.cpp
  secretstore_system.cpp
  storagepresets.cpp
  mainwindow.cpp
  realhome.cpp
  singleinstance.cpp
  statuscoalescer.h
  statusmodel.cpp
  statuspage.cpp
  statustracker.cpp
  synccontroller.cpp
  syncstatus.cpp
  trayicons.cpp
  traymenu.cpp
  updatecheck.cpp
  app.qrc)
target_include_directories(jdapp PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# The engine has a function named emit(), which Qt's keyword macros would break; the app writes Q_EMIT and Q_SIGNALS.
target_compile_definitions(jdapp PUBLIC QT_NO_KEYWORDS)
target_link_libraries(jdapp PUBLIC driveengine jdlook Qt6::Widgets Qt6::PrintSupport Qt6::Svg Qt6::Network)
# The password store of each system (see secretstore_system.cpp): no library, only the system's own interface.
if(WIN32)
  target_link_libraries(jdapp PUBLIC advapi32)
elseif(APPLE)
  # (ServiceManagement: the login item of autostart_mac.mm, SMAppService, macOS 13 and newer; AppKit and Foundation come with Qt)
  enable_language(OBJCXX)
  target_sources(jdapp PRIVATE autostart_mac.mm)
  set_source_files_properties(autostart_mac.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
  target_link_libraries(jdapp PUBLIC "-framework Security" "-framework CoreFoundation" "-framework ServiceManagement" "-framework AppKit" "-framework Foundation")
elseif(TARGET Qt6::DBus)
  target_link_libraries(jdapp PUBLIC Qt6::DBus)
  target_compile_definitions(jdapp PUBLIC JD_HAVE_DBUS)
endif()
# Linux file manager marks (emblems): GIO's library is opened at run time (dlopen), so there is no GLib header or link, only libdl.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_sources(jdapp PRIVATE gioemblems.cpp)
  target_link_libraries(jdapp PUBLIC ${CMAKE_DL_LIBS})
endif()
if(MSVC)
  target_compile_options(jdapp PRIVATE /W4)
else()
  target_compile_options(jdapp PRIVATE -Wall -Wextra)
endif()

add_executable(jeffdrive WIN32 MACOSX_BUNDLE main.cpp)
target_link_libraries(jeffdrive PRIVATE jdapp)
target_compile_definitions(jeffdrive PRIVATE JD_VERSION="${PROJECT_VERSION}")
if(APPLE)
  # JeffDrive.app: a menu-bar program (the Info.plist makes it LSUIElement: no Dock icon). The icon is made here from resources/app.png with
  # the Mac's own tools (sips and iconutil), so no binary icon is kept in the repository; the picture is 256 px, so the set stops there.
  set(JD_ICONSET ${CMAKE_CURRENT_BINARY_DIR}/JeffDrive.iconset)
  set(JD_ICNS ${CMAKE_CURRENT_BINARY_DIR}/JeffDrive.icns)
  set(JD_ICON_PNG ${CMAKE_SOURCE_DIR}/resources/app.png)
  add_custom_command(OUTPUT ${JD_ICNS}
    COMMAND ${CMAKE_COMMAND} -E rm -rf ${JD_ICONSET}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${JD_ICONSET}
    COMMAND sips -z 16 16 ${JD_ICON_PNG} --out ${JD_ICONSET}/icon_16x16.png
    COMMAND sips -z 32 32 ${JD_ICON_PNG} --out ${JD_ICONSET}/icon_16x16@2x.png
    COMMAND sips -z 32 32 ${JD_ICON_PNG} --out ${JD_ICONSET}/icon_32x32.png
    COMMAND sips -z 64 64 ${JD_ICON_PNG} --out ${JD_ICONSET}/icon_32x32@2x.png
    COMMAND sips -z 128 128 ${JD_ICON_PNG} --out ${JD_ICONSET}/icon_128x128.png
    COMMAND sips -z 256 256 ${JD_ICON_PNG} --out ${JD_ICONSET}/icon_128x128@2x.png
    COMMAND sips -z 256 256 ${JD_ICON_PNG} --out ${JD_ICONSET}/icon_256x256.png
    COMMAND iconutil -c icns ${JD_ICONSET} -o ${JD_ICNS}
    DEPENDS ${JD_ICON_PNG}
    VERBATIM)
  set_source_files_properties(${JD_ICNS} PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
  target_sources(jeffdrive PRIVATE ${JD_ICNS})
  set_target_properties(jeffdrive PROPERTIES
    OUTPUT_NAME JeffDrive
    MACOSX_BUNDLE_INFO_PLIST ${CMAKE_SOURCE_DIR}/packaging/macos/Info.plist.in
    MACOSX_BUNDLE_GUI_IDENTIFIER com.jeffoffice.jeffdrive
    MACOSX_BUNDLE_ICON_FILE JeffDrive.icns
    MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION}
    MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION}
    # (the line the About page shows, from the same words; tools/check_dmg.sh compares the two)
    MACOSX_BUNDLE_COPYRIGHT "Copyright © 2026 JeffOffice LLC.")
endif()

add_executable(jeffdriveapptests
  tests/main.cpp
  tests/syncstatus_test.cpp
  tests/statusmodel_test.cpp
  tests/statuspage_test.cpp
  tests/statusreal_test.cpp
  tests/historymodel_test.cpp
  tests/retentionmodel_test.cpp
  tests/historyscreens_test.cpp
  tests/exportpage_test.cpp
  tests/sharemodel_test.cpp
  tests/sharepage_test.cpp
  tests/shareshots_test.cpp
  tests/appsettings_test.cpp
  tests/autostart_test.cpp
  tests/conflictnotice_test.cpp
  tests/comebackmodel_test.cpp
  tests/comebacknotice_test.cpp
  tests/comebackwiring_test.cpp
  tests/settingspage_test.cpp
  tests/drivestab_test.cpp
  tests/aboutpage_test.cpp
  tests/updater_test.cpp
  tests/synccontroller_test.cpp
  tests/driveconfig_test.cpp
  tests/runnerbridge_test.cpp
  tests/traymenu_test.cpp
  tests/trayicons_test.cpp
  tests/mainwindow_test.cpp
  tests/markindex_test.cpp
  tests/emblemmarks_test.cpp
  tests/quit_test.cpp
  tests/singleinstance_test.cpp
  tests/realhome_test.cpp
  tests/look_test.cpp
  tests/secretstore_test.cpp
  tests/storagepresets_test.cpp
  tests/bucketcheck_test.cpp
  tests/setupmodel_test.cpp
  tests/setupmodel_check_test.cpp
  tests/setupwindow_test.cpp
  tests/setupmodel_fix_test.cpp
  tests/setupwindow_fix_test.cpp
  tests/shots_test.cpp
  tests/statusshots_test.cpp
  tests/historyshots_test.cpp
  tests/exportshots_test.cpp
  tests/settingsshots_test.cpp
  tests/aboutshots_test.cpp)
target_include_directories(jeffdriveapptests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_SOURCE_DIR}/tests)
target_link_libraries(jeffdriveapptests PRIVATE jdapp Qt6::Test)
target_compile_definitions(jeffdriveapptests PRIVATE JD_VERSION="${PROJECT_VERSION}" JD_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
if(JD_RELEASE_BUILD)
  target_compile_definitions(jeffdriveapptests PRIVATE JD_RELEASE_BUILD=1)
endif()
add_test(NAME jeffdriveapptests COMMAND jeffdriveapptests)
set_tests_properties(jeffdriveapptests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# Where a Linux install puts things (tools/check_install_layout.sh checks it). Everything else the program needs is compiled in
# (app.qrc holds the icon, the license texts, and the manifest), so no translation or data file is installed. Windows and macOS
# are packaged by their own jobs (packaging/windows, packaging/macos).
if(UNIX AND NOT APPLE)
  include(GNUInstallDirs)
  set(JD_ROOT ${CMAKE_SOURCE_DIR})
  # (the installed program keeps the build's run path: CMake's rewrite of it fails on a trailing colon the Qt link line has, and the
  # packaging jobs set the run path they need)
  set(CMAKE_SKIP_INSTALL_RPATH ON)
  install(TARGETS jeffdrive RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
  install(FILES ${JD_ROOT}/packaging/com.jeffoffice.jeffdrive.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
  install(FILES ${JD_ROOT}/resources/app.png DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/256x256/apps RENAME jeffdrive.png)
  # The three emblems the file manager marks use (app/marksettings.h, tools/make_emblems.py): a file manager looks them up by name in the
  # hicolor theme, so every Linux package (.deb, AppImage, snap) carries them because each copies what this install makes under share/.
  foreach(JD_EMBLEM jeffdrive-synced jeffdrive-syncing jeffdrive-problem)
    install(FILES ${JD_ROOT}/resources/emblems/scalable/${JD_EMBLEM}.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/emblems)
    foreach(JD_PX 16 22 24 32)
      install(FILES ${JD_ROOT}/resources/emblems/${JD_PX}x${JD_PX}/${JD_EMBLEM}.png DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/${JD_PX}x${JD_PX}/emblems)
    endforeach()
  endforeach()
  # The license files, and every text the About page's manifest names (the manifest is read here, so the two cannot drift apart).
  set(JD_MANIFEST ${JD_ROOT}/resources/licenses/manifest.json)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${JD_MANIFEST})
  set(JD_DOC_FILES ${JD_ROOT}/LICENSE ${JD_ROOT}/ADDITIONAL-TERMS.md ${JD_MANIFEST})
  file(READ ${JD_MANIFEST} JD_MANIFEST_TEXT)
  string(JSON JD_PART_COUNT LENGTH "${JD_MANIFEST_TEXT}" components)
  math(EXPR JD_PART_LAST "${JD_PART_COUNT} - 1")
  foreach(i RANGE ${JD_PART_LAST})
    # (a part with a "platforms" list that leaves Linux out is not in a Linux package)
    string(JSON JD_PART_PLATFORMS ERROR_VARIABLE JD_NO_PLATFORMS GET "${JD_MANIFEST_TEXT}" components ${i} platforms)
    if(JD_NO_PLATFORMS STREQUAL "NOTFOUND" AND NOT JD_PART_PLATFORMS MATCHES "\"linux\"")
      continue()
    endif()
    string(JSON JD_PART_TEXT GET "${JD_MANIFEST_TEXT}" components ${i} text)
    string(REPLACE "+" ";" JD_PART_TEXT "${JD_PART_TEXT}")   # (a text named "A+B" is two files)
    foreach(JD_ONE_TEXT ${JD_PART_TEXT})
      if(NOT JD_ONE_TEXT MATCHES "^(LICENSE|ADDITIONAL-TERMS\\.md)$")   # (the two files above)
        list(APPEND JD_DOC_FILES ${JD_ROOT}/resources/licenses/${JD_ONE_TEXT})
      endif()
    endforeach()
  endforeach()
  list(REMOVE_DUPLICATES JD_DOC_FILES)
  install(FILES ${JD_DOC_FILES} DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/jeffdrive)
endif()
