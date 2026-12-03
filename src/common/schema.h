// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <QString>

namespace ContactStore
{
class Database;

// Version of the table layout. Readers refuse any other version; the
// service upgrades older databases in place.
constexpr int SchemaVersion = 2;

// Account and address book created with the database ("On the phone").
constexpr qint64 LocalAccountId = 1;
constexpr qint64 LocalAddressBookId = 1;

inline constexpr char ServiceName[] = "io.github.masterxq.ContactStore1";
inline constexpr char ObjectPath[] = "/io/github/masterxq/ContactStore1";
inline constexpr char Interface[] = "io.github.masterxq.ContactStore1";
inline constexpr char UriScheme[] = "contactstore";

// $XDG_DATA_HOME/contactstore/contacts.db
QString databasePath();

namespace Schema
{
// Connection settings of the single writer: WAL, synchronous=FULL.
bool configureWriter(Database &db);
// Connection settings of a reader: query_only, busy timeout.
bool configureReader(Database &db);
// Creates the tables or upgrades them to SchemaVersion.
bool createOrUpgrade(Database &db, QString *error);
// schema_version from meta, 0 if there is none.
int version(Database &db);
}

}
