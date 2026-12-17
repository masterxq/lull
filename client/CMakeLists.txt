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
