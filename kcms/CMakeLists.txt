# SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
# SPDX-License-Identifier: LGPL-2.1-or-later

foreach(page IN ITEMS virtualmemory hibernation diskencryption tpm)
    set(plugin kcm_${page})
    configure_file(module.cpp.in ${plugin}.cpp @ONLY)
    kcmutils_add_qml_kcm(${plugin} SOURCES ${CMAKE_CURRENT_BINARY_DIR}/${plugin}.cpp)
    target_include_directories(${plugin} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(${plugin} PRIVATE psecore KF6::KCMUtilsQuick KF6::CoreAddons)
    if(page MATCHES "^(virtualmemory|hibernation)$")
        target_compile_definitions(${plugin} PRIVATE SWAP_SETTINGS PSE_SERVICE_FILE="${KDE_INSTALL_FULL_DBUSSYSTEMSERVICEDIR}/org.kde.PlasmaSwap.service")
        target_link_libraries(${plugin} PRIVATE Qt6::DBus Qt6::Widgets KF6::I18n)
    elseif(page MATCHES "^(diskencryption|tpm)$")
        target_sources(${plugin} PRIVATE passphrases.cpp)
        target_link_libraries(${plugin} PRIVATE Qt6::PrintSupport)
        target_compile_definitions(${plugin} PRIVATE DISK_SETTINGS TRANSLATION_DOMAIN="plasma-system-extensions")
        target_link_libraries(${plugin} PRIVATE Qt6::DBus Qt6::Widgets KF6::I18n)
    endif()
endforeach()
