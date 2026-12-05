# SPDX-FileCopyrightText: 2026 masterxq
# SPDX-License-Identifier: BSD-3-Clause
cmake_minimum_required(VERSION 3.20)
project(contactstore LANGUAGES CXX VERSION 0.2.4)

# TUXLING: the build for the tuxling system. Needs a KPeople with
# BasePersonsDataSourceV3 (address books, contact lookup).
option(TUXLING "Build with the extensions of the tuxling system" OFF)

find_package(ECM 6.0 REQUIRED NO_MODULE)
set(CMAKE_MODULE_PATH ${ECM_MODULE_PATH})
include(KDEInstallDirs)
include(KDECMakeSettings)
include(KDECompilerSettings NO_POLICY_SCOPE)
include(ECMAddTests)
include(CheckCXXSourceCompiles)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Qt6 6.5 REQUIRED COMPONENTS Core Gui DBus Concurrent Network)
find_package(KF6 6.0 REQUIRED COMPONENTS People Contacts Config CoreAddons DAV)
# The CMake package of Debian's libphonenumber-dev refers to static
# libraries it does not ship; look for the shared library directly.
find_library(PHONENUMBER_LIBRARY NAMES phonenumber REQUIRED)
find_path(PHONENUMBER_INCLUDE_DIR phonenumbers/phonenumberutil.h REQUIRED)
add_library(PhoneNumber::PhoneNumber UNKNOWN IMPORTED)
set_target_properties(PhoneNumber::PhoneNumber PROPERTIES IMPORTED_LOCATION ${PHONENUMBER_LIBRARY}
    INTERFACE_INCLUDE_DIRECTORIES ${PHONENUMBER_INCLUDE_DIR})
find_package(SQLite3 REQUIRED)

if(TUXLING)
    set(CMAKE_REQUIRED_LIBRARIES KF6::PeopleBackend)
    check_cxx_source_compiles("
        #include <KPeopleBackend/BasePersonsDataSource>
        struct S : KPeople::BasePersonsDataSourceV3 { using BasePersonsDataSourceV3::BasePersonsDataSourceV3; };
        int main() { return 0; }" HAVE_KPEOPLE_V3)
    unset(CMAKE_REQUIRED_LIBRARIES)
    if(NOT HAVE_KPEOPLE_V3)
        message(FATAL_ERROR "TUXLING needs KPeople with BasePersonsDataSourceV3")
    endif()
endif()

add_subdirectory(src)
add_subdirectory(data)
if(BUILD_TESTING)
    find_package(Qt6 REQUIRED COMPONENTS Test)
    add_subdirectory(autotests)
endif()

message(STATUS "TUXLING: ${TUXLING}")
