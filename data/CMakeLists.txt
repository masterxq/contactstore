# SPDX-FileCopyrightText: 2026 masterxq
# SPDX-License-Identifier: BSD-3-Clause
set(LIBEXEC ${CMAKE_INSTALL_PREFIX}/${KDE_INSTALL_LIBEXECDIR})
configure_file(io.github.masterxq.ContactStore1.service.in io.github.masterxq.ContactStore1.service @ONLY)
configure_file(contactstored.service.in contactstored.service @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/io.github.masterxq.ContactStore1.service DESTINATION ${KDE_INSTALL_DBUSSERVICEDIR})
install(FILES io.github.masterxq.ContactStore1.xml DESTINATION ${KDE_INSTALL_DBUSINTERFACEDIR})
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/contactstored.service contactstore-import.service DESTINATION ${KDE_INSTALL_SYSTEMDUSERUNITDIR})
