# JeffDrive's desktop app: the program, and its tests as a program of their own.
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

add_library(jdapp STATIC
  appshell.cpp
  look.cpp
  mainwindow.cpp
  singleinstance.cpp
  statuspage.cpp
  synccontroller.cpp
  syncstatus.cpp
  trayicons.cpp
  traymenu.cpp
  app.qrc)
target_include_directories(jdapp PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(jdapp PUBLIC jdlook Qt6::Widgets Qt6::Svg Qt6::Network)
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
  tests/synccontroller_test.cpp
  tests/traymenu_test.cpp
  tests/trayicons_test.cpp
  tests/mainwindow_test.cpp
  tests/singleinstance_test.cpp
  tests/look_test.cpp
  tests/shots_test.cpp)
target_include_directories(jeffdriveapptests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
target_link_libraries(jeffdriveapptests PRIVATE jdapp Qt6::Test)
target_compile_definitions(jeffdriveapptests PRIVATE JD_VERSION="${PROJECT_VERSION}")
add_test(NAME jeffdriveapptests COMMAND jeffdriveapptests)
set_tests_properties(jeffdriveapptests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
