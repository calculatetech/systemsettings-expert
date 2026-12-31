# SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
# SPDX-License-Identifier: LGPL-2.1-or-later

find_package(Qt6 REQUIRED COMPONENTS Test Widgets)
add_executable(inventory_test inventory_test.cpp)
target_link_libraries(inventory_test PRIVATE psecore KF6::KCMUtilsQuick Qt6::Quick Qt6::Test Qt6::Widgets)
add_dependencies(inventory_test kcm_virtualmemory kcm_hibernation kcm_diskencryption kcm_tpm)
foreach(test IN ITEMS externalSleep automaticResume sleepSecurity sleepSettings swapStopSafety swapMethods swapSetupControls swapOwnership swapStartup zswapStartup empty mixed ext4 ambiguous volatileSwap targets bootVolumes visibility disclosure devices inaccessible tpmEvidence)
    add_test(NAME inventory_${test} COMMAND inventory_test ${test} WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(inventory_${test} PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QUICK_BACKEND=software;LANG=C.UTF-8;LANGUAGE=C;QT_PLUGIN_PATH=${CMAKE_BINARY_DIR}/bin")
endforeach()

add_executable(luks_test luks_test.cpp)
target_link_libraries(luks_test PRIVATE psecredentials Qt6::Test PkgConfig::CRYPTSETUP)
add_test(NAME luks COMMAND luks_test)
set_tests_properties(luks PROPERTIES ENVIRONMENT "LANGUAGE=C")

find_program(DBUS_RUN_SESSION dbus-run-session)
if(DBUS_RUN_SESSION)
    add_executable(encryption_dialog_test encryption_dialog_test.cpp ../kcms/passphrases.cpp)
    target_compile_definitions(encryption_dialog_test PRIVATE TRANSLATION_DOMAIN="plasma-system-extensions")
    target_link_libraries(encryption_dialog_test PRIVATE psecore Qt6::Test Qt6::DBus Qt6::PrintSupport KF6::I18n)
    add_test(NAME encryption_dialog COMMAND ${DBUS_RUN_SESSION} -- $<TARGET_FILE:encryption_dialog_test>)
    set_tests_properties(encryption_dialog PROPERTIES TIMEOUT 30 ENVIRONMENT "LANGUAGE=C;LANG=C.UTF-8;QT_QPA_PLATFORM=offscreen")
endif()
