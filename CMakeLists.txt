# SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
# SPDX-License-Identifier: LGPL-2.1-or-later

cmake_minimum_required(VERSION 3.22)
project(plasma-system-extensions VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
find_package(ECM 6.0 REQUIRED NO_MODULE)
list(APPEND CMAKE_MODULE_PATH ${ECM_MODULE_PATH})
include(KDEInstallDirs)
include(KDECMakeSettings)
include(CTest)
find_package(Qt6 6.6 REQUIRED COMPONENTS Concurrent DBus Quick)
find_package(KF6 REQUIRED COMPONENTS CoreAddons I18n KCMUtils Kirigami)

add_library(psecore SHARED core/probe.cpp core/inventory.cpp core/pages.cpp)
target_include_directories(psecore PUBLIC core)
target_compile_definitions(psecore PRIVATE TRANSLATION_DOMAIN="plasma-system-extensions")
target_link_libraries(psecore PUBLIC Qt6::Core PRIVATE Qt6::Concurrent Qt6::DBus KF6::I18n)
set_target_properties(psecore PROPERTIES SOVERSION 0)
install(TARGETS psecore LIBRARY DESTINATION ${KDE_INSTALL_LIBDIR} NAMELINK_SKIP)

add_subdirectory(kcms)
if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
ki18n_install(po)
