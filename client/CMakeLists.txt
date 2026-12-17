# SPDX-License-Identifier: GPL-2.0-or-later
# Client library of lull. In another project: add_subdirectory(<this directory>) or FetchContent, then link the
# target lullclient; with the installed package: find_package(LullClient) and link Lull::Client.
cmake_minimum_required(VERSION 3.20)
if(NOT TARGET Qt6::DBus)
    find_package(Qt6 6.5 REQUIRED COMPONENTS Core DBus)
endif()
add_library(lullclient STATIC lullclient.cpp lullclient.h)
set_target_properties(lullclient PROPERTIES AUTOMOC ON POSITION_INDEPENDENT_CODE ON CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
target_link_libraries(lullclient PUBLIC Qt6::Core Qt6::DBus)
target_include_directories(lullclient PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}> $<INSTALL_INTERFACE:include/lull>)
add_library(Lull::Client ALIAS lullclient)

# installed with lull itself (package lull-dev), not when another project builds this directory as part of its own
if(CMAKE_PROJECT_NAME STREQUAL "lull")
    include(GNUInstallDirs)
    include(CMakePackageConfigHelpers)
    set_target_properties(lullclient PROPERTIES EXPORT_NAME Client)
    install(TARGETS lullclient EXPORT LullClientTargets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
    install(FILES lullclient.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/lull)
    install(EXPORT LullClientTargets NAMESPACE Lull:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/LullClient)
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/LullClientConfig.cmake
         "include(CMakeFindDependencyMacro)\nfind_dependency(Qt6 COMPONENTS Core DBus)\ninclude(\"\${CMAKE_CURRENT_LIST_DIR}/LullClientTargets.cmake\")\n")
    write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/LullClientConfigVersion.cmake
                                     VERSION ${PROJECT_VERSION} COMPATIBILITY SameMajorVersion)
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/LullClientConfig.cmake ${CMAKE_CURRENT_BINARY_DIR}/LullClientConfigVersion.cmake
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/LullClient)
endif()
