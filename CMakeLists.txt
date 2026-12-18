cmake_minimum_required(VERSION 3.20)
project(lull LANGUAGES CXX VERSION 0.2.2)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 6.5 REQUIRED COMPONENTS Core DBus)
include(GNUInstallDirs)

add_executable(lulld src/main.cpp src/scheduler.cpp src/scheduler.h src/plan.h src/network.cpp src/network.h src/wifi.cpp src/wifi.h
               src/apps.cpp src/apps.h src/powerstate.cpp src/powerstate.h src/wakes.cpp src/wakes.h src/wakeentry.h src/work.cpp src/work.h)
target_link_libraries(lulld PRIVATE Qt6::Core Qt6::DBus)
target_compile_definitions(lulld PRIVATE QT_NO_CAST_FROM_ASCII QT_NO_KEYWORDS)
install(TARGETS lulld DESTINATION ${CMAKE_INSTALL_LIBEXECDIR})

configure_file(data/io.github.masterxq.Lull1.service.in io.github.masterxq.Lull1.service @ONLY)
configure_file(data/lull.service.in lull.service @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/io.github.masterxq.Lull1.service DESTINATION ${CMAKE_INSTALL_DATADIR}/dbus-1/services)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/lull.service DESTINATION ${CMAKE_INSTALL_PREFIX}/lib/systemd/user)
install(FILES data/io.github.masterxq.Lull1.xml DESTINATION ${CMAKE_INSTALL_DATADIR}/dbus-1/interfaces)
install(FILES data/lull.conf DESTINATION ${CMAKE_INSTALL_DATADIR}/lull)

add_executable(lull-system src/system/main.cpp src/system/packetwatch.cpp src/system/packetwatch.h)
target_link_libraries(lull-system PRIVATE Qt6::Core Qt6::DBus)
target_compile_definitions(lull-system PRIVATE QT_NO_CAST_FROM_ASCII QT_NO_KEYWORDS)
install(TARGETS lull-system DESTINATION ${CMAKE_INSTALL_LIBEXECDIR})
configure_file(data/lull-system.service.in lull-system.service @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/lull-system.service DESTINATION ${CMAKE_INSTALL_PREFIX}/lib/systemd/system)
install(FILES data/io.github.masterxq.Lull1.System.conf DESTINATION ${CMAKE_INSTALL_DATADIR}/dbus-1/system.d)
install(FILES data/io.github.masterxq.Lull1.System.xml DESTINATION ${CMAKE_INSTALL_DATADIR}/dbus-1/interfaces)

add_executable(lullctl src/lullctl.cpp src/wakeentry.h)
target_link_libraries(lullctl PRIVATE Qt6::Core Qt6::DBus)
target_compile_definitions(lullctl PRIVATE QT_NO_CAST_FROM_ASCII QT_NO_KEYWORDS)
install(TARGETS lullctl DESTINATION ${CMAKE_INSTALL_BINDIR})

# client library for applications: a static library with one header, also usable with add_subdirectory(client)
add_subdirectory(client)

add_executable(lull-probe tests/probe.cpp)
target_link_libraries(lull-probe PRIVATE lullclient)

add_executable(lull-plan-test tests/plan-test.cpp src/plan.h)
target_link_libraries(lull-plan-test PRIVATE Qt6::Core)
enable_testing()
add_test(NAME plan COMMAND lull-plan-test)
add_test(NAME conf COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/conf-test.sh ${CMAKE_CURRENT_SOURCE_DIR}/data/lull.conf
                           ${CMAKE_CURRENT_SOURCE_DIR}/src/scheduler.cpp)
