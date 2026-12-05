# SPDX-FileCopyrightText: 2026 masterxq
# SPDX-License-Identifier: BSD-3-Clause

# Shared by the service and the KPeople plugin: schema, reading, vCard and
# phone number handling.
add_library(contactstore-common STATIC
    common/phone.cpp
    common/reader.cpp
    common/schema.cpp
    common/sqlite.cpp
    common/vcard.cpp
)
set_target_properties(contactstore-common PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(contactstore-common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/common)
target_link_libraries(contactstore-common PUBLIC Qt6::Core KF6::Contacts SQLite3::SQLite3 PRIVATE PhoneNumber::PhoneNumber)
target_compile_definitions(contactstore-common PUBLIC CONTACTSTORE_VERSION="${PROJECT_VERSION}")
if(TUXLING)
    target_compile_definitions(contactstore-common PUBLIC TUXLING CONTACTSTORE_KPEOPLE_V3)
endif()

# The writer; also linked into the tests.
add_library(contactstored-core STATIC
    daemon/migration.cpp
    daemon/onlineaccounts.cpp
    daemon/service.cpp
    daemon/store.cpp
    daemon/sync.cpp
    daemon/wakemonitor.cpp
)
target_include_directories(contactstored-core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/daemon)
target_link_libraries(contactstored-core PUBLIC contactstore-common Qt6::Gui Qt6::DBus Qt6::Network KF6::ConfigCore KF6::DAV)

add_executable(contactstored daemon/main.cpp)
target_link_libraries(contactstored PRIVATE contactstored-core)
install(TARGETS contactstored DESTINATION ${KDE_INSTALL_LIBEXECDIR})

kcoreaddons_add_plugin(contactstore SOURCES plugin/contactstoreplugin.cpp plugin/contactstoreplugin.h INSTALL_NAMESPACE "kpeople/datasource")
target_link_libraries(contactstore PRIVATE contactstore-common KF6::PeopleBackend KF6::CoreAddons Qt6::DBus Qt6::Gui Qt6::Concurrent)
