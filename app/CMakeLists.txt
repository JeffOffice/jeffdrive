# JeffDrive's desktop app: the program, and its tests as a program of their own.
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

add_library(jdapp STATIC
  aboutpage.cpp
  appshell.cpp
  appsettings.cpp
  autostart.cpp
  conflictnotice.cpp
  clipboardguard.cpp
  bucketcheck.cpp
  driveconfig.cpp
  drivedisconnect.cpp
  drivestab.cpp
  drivestore.cpp
  exportmodel.cpp
  exportpage.cpp
  historymodel.cpp
  historyscreens.cpp
  look.cpp
  pagekit.cpp
  runnerbridge.cpp
  secretstore.cpp
  secretedit.cpp
  setupscreens.cpp
  setupmodel.cpp
  setupwindow.cpp
  settingspage.cpp
  secretstore_system.cpp
  storagepresets.cpp
  mainwindow.cpp
  singleinstance.cpp
  statuscoalescer.h
  statusmodel.cpp
  statuspage.cpp
  statustracker.cpp
  synccontroller.cpp
  syncstatus.cpp
  trayicons.cpp
  traymenu.cpp
  app.qrc)
target_include_directories(jdapp PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# The engine has a function named emit(), which Qt's keyword macros would break; the app writes Q_EMIT and Q_SIGNALS.
target_compile_definitions(jdapp PUBLIC QT_NO_KEYWORDS)
target_link_libraries(jdapp PUBLIC driveengine jdlook Qt6::Widgets Qt6::PrintSupport Qt6::Svg Qt6::Network)
# The password store of each system (see secretstore_system.cpp): no library, only the system's own interface.
if(WIN32)
  target_link_libraries(jdapp PUBLIC advapi32)
elseif(APPLE)
  target_link_libraries(jdapp PUBLIC "-framework Security" "-framework CoreFoundation")
elseif(TARGET Qt6::DBus)
  target_link_libraries(jdapp PUBLIC Qt6::DBus)
  target_compile_definitions(jdapp PUBLIC JD_HAVE_DBUS)
endif()
if(MSVC)
  target_compile_options(jdapp PRIVATE /W4)
else()
  target_compile_options(jdapp PRIVATE -Wall -Wextra)
endif()

add_executable(jeffdrive WIN32 main.cpp)
target_link_libraries(jeffdrive PRIVATE jdapp)
target_compile_definitions(jeffdrive PRIVATE JD_VERSION="${PROJECT_VERSION}")

add_executable(jeffdriveapptests
  tests/main.cpp
  tests/syncstatus_test.cpp
  tests/statusmodel_test.cpp
  tests/statuspage_test.cpp
  tests/statusreal_test.cpp
  tests/historymodel_test.cpp
  tests/historyscreens_test.cpp
  tests/exportpage_test.cpp
  tests/appsettings_test.cpp
  tests/autostart_test.cpp
  tests/conflictnotice_test.cpp
  tests/settingspage_test.cpp
  tests/drivestab_test.cpp
  tests/aboutpage_test.cpp
  tests/synccontroller_test.cpp
  tests/driveconfig_test.cpp
  tests/runnerbridge_test.cpp
  tests/traymenu_test.cpp
  tests/trayicons_test.cpp
  tests/mainwindow_test.cpp
  tests/singleinstance_test.cpp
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
