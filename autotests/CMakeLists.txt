# SPDX-FileCopyrightText: 2026 masterxq
# SPDX-License-Identifier: BSD-3-Clause

# All tests run on a private session bus (dbus-run-session with the
# configuration below): no desktop services can be activated, only the
# contactstored of this build.
remove_definitions(-DQT_USE_QSTRINGBUILDER)
find_program(DBUS_RUN_SESSION dbus-run-session REQUIRED)
set(TEST_SERVICE_DIR ${CMAKE_CURRENT_BINARY_DIR}/services)
configure_file(session.conf.in ${CMAKE_CURRENT_BINARY_DIR}/session.conf @ONLY)
file(MAKE_DIRECTORY ${TEST_SERVICE_DIR})
file(GENERATE OUTPUT ${TEST_SERVICE_DIR}/io.github.masterxq.ContactStore1.service CONTENT
"[D-BUS Service]
Name=io.github.masterxq.ContactStore1
Exec=$<TARGET_FILE:contactstored> --idle-timeout=2
")

function(contactstore_test name)
    add_executable(${name} ${name}.cpp testutil.h)
    target_link_libraries(${name} PRIVATE contactstored-core Qt6::Test ${ARGN})
    set(home ${CMAKE_CURRENT_BINARY_DIR}/home-${name})
    add_test(NAME ${name} COMMAND ${DBUS_RUN_SESSION} --config-file=${CMAKE_CURRENT_BINARY_DIR}/session.conf -- $<TARGET_FILE:${name}>)
    set_tests_properties(${name} PROPERTIES ENVIRONMENT
        "XDG_DATA_HOME=${home}/data;XDG_CONFIG_HOME=${home}/config;XDG_CACHE_HOME=${home}/cache;TEST_HOME=${home};QT_QPA_PLATFORM=offscreen;LC_ALL=C.UTF-8;LANG=de_DE.UTF-8;CONTACTSTORE_PLUGIN=$<TARGET_FILE:contactstore>")
endfunction()

contactstore_test(phonetest)
contactstore_test(vcardtest)
contactstore_test(mergetest)
contactstore_test(storetest)
contactstore_test(migrationtest)
contactstore_test(servicetest)
contactstore_test(plugintest KF6::People KF6::PeopleBackend KF6::CoreAddons)
contactstore_test(synctest)
set_tests_properties(synctest PROPERTIES TIMEOUT 300)
set_property(TEST synctest APPEND PROPERTY ENVIRONMENT "CONTACTSTORED=$<TARGET_FILE:contactstored>")
add_dependencies(synctest contactstored)
add_dependencies(servicetest contactstored)
add_dependencies(plugintest contactstored contactstore)
