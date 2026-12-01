cmake_minimum_required(VERSION 3.20)
project(moblix-maintenance LANGUAGES CXX VERSION 0.1.0)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 6.5 REQUIRED COMPONENTS Core DBus)
include(GNUInstallDirs)

add_executable(moblix-maintenance src/main.cpp src/scheduler.cpp src/scheduler.h)
target_link_libraries(moblix-maintenance PRIVATE Qt6::Core Qt6::DBus)
target_compile_definitions(moblix-maintenance PRIVATE QT_NO_CAST_FROM_ASCII QT_NO_KEYWORDS)
install(TARGETS moblix-maintenance DESTINATION ${CMAKE_INSTALL_LIBEXECDIR})

configure_file(data/org.moblix.Maintenance1.service.in org.moblix.Maintenance1.service @ONLY)
configure_file(data/moblix-maintenance.service.in moblix-maintenance.service @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/org.moblix.Maintenance1.service DESTINATION ${CMAKE_INSTALL_DATADIR}/dbus-1/services)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/moblix-maintenance.service DESTINATION ${CMAKE_INSTALL_PREFIX}/lib/systemd/user)
install(FILES data/org.moblix.Maintenance1.xml DESTINATION ${CMAKE_INSTALL_DATADIR}/dbus-1/interfaces)
install(FILES data/moblix-maintenance.conf DESTINATION ${CMAKE_INSTALL_DATADIR}/moblix-maintenance)

add_executable(maintenance-probe tests/probe.cpp)
target_link_libraries(maintenance-probe PRIVATE Qt6::Core Qt6::DBus)
