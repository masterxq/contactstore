# SPDX-FileCopyrightText: 2026 masterxq
# SPDX-License-Identifier: BSD-3-Clause
set(LIBEXEC ${CMAKE_INSTALL_PREFIX}/${KDE_INSTALL_LIBEXECDIR})
configure_file(io.github.masterxq.ContactStore1.service.in io.github.masterxq.ContactStore1.service @ONLY)
configure_file(contactstored.service.in contactstored.service @ONLY)
configure_file(io.github.masterxq.contactstore.desktop.in io.github.masterxq.contactstore.desktop @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/io.github.masterxq.contactstore.desktop DESTINATION ${KDE_INSTALL_APPDIR})
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/io.github.masterxq.ContactStore1.service DESTINATION ${KDE_INSTALL_DBUSSERVICEDIR})
install(FILES io.github.masterxq.ContactStore1.xml DESTINATION ${KDE_INSTALL_DBUSINTERFACEDIR})
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/contactstored.service contactstore-session.service contactstore-session.path DESTINATION ${KDE_INSTALL_SYSTEMDUSERUNITDIR})
