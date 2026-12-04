// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "schema.h"
#include "sqlite.h"

#include <QStandardPaths>

namespace ContactStore
{

QString databasePath()
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + QLatin1String("/contactstore/contacts.db");
}

namespace Schema
{

// Version 1, upgraded below. The CardDAV synchronisation writes: href/etag
// (the resource on the server), dirty (local changes not yet uploaded),
// base_vcard (last server state of a dirty contact, photo included, for the
// three-way merge), sync_token/ctag (address book state, RFC 6578), and per
// account the outcome of the last run.
// Every change to a contact row sets contacts.serial to the incremented
// meta.serial; deleted rows stay as tombstones (deleted = 1, data cleared)
// until no reader or upload needs them.
static const char createV1[] = R"sql(
CREATE TABLE meta (
    key TEXT PRIMARY KEY NOT NULL,
    value
);
CREATE TABLE accounts (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    kind TEXT NOT NULL,
    koa_id TEXT UNIQUE,
    display_name TEXT NOT NULL,
    icon TEXT,
    enabled INTEGER NOT NULL DEFAULT 1,
    sync_interval INTEGER NOT NULL DEFAULT 0,
    last_sync INTEGER,
    last_error TEXT,
    last_error_time INTEGER
);
CREATE TABLE addressbooks (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    account_id INTEGER NOT NULL REFERENCES accounts(id),
    remote_url TEXT,
    display_name TEXT NOT NULL,
    read_only INTEGER NOT NULL DEFAULT 0,
    visible INTEGER NOT NULL DEFAULT 1,
    sync_token TEXT,
    ctag TEXT,
    last_sync INTEGER,
    UNIQUE (account_id, remote_url)
);
CREATE TABLE photos (
    hash TEXT PRIMARY KEY NOT NULL,
    data BLOB NOT NULL,
    mime TEXT NOT NULL,
    thumb BLOB
);
CREATE TABLE contacts (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    addressbook_id INTEGER NOT NULL,
    uid TEXT NOT NULL,
    href TEXT,
    etag TEXT,
    vcard TEXT NOT NULL,
    base_vcard TEXT,
    display_name TEXT NOT NULL DEFAULT '',
    sort_key TEXT NOT NULL DEFAULT '',
    primary_phone TEXT,
    primary_email TEXT,
    photo_hash TEXT REFERENCES photos(hash),
    dirty INTEGER NOT NULL DEFAULT 0,
    deleted INTEGER NOT NULL DEFAULT 0,
    serial INTEGER NOT NULL,
    created INTEGER NOT NULL,
    modified INTEGER NOT NULL,
    import_source TEXT
);
CREATE UNIQUE INDEX contacts_href ON contacts (addressbook_id, href) WHERE deleted = 0 AND href IS NOT NULL;
CREATE UNIQUE INDEX contacts_uid ON contacts (addressbook_id, uid) WHERE deleted = 0;
CREATE INDEX contacts_serial ON contacts (serial);
CREATE INDEX contacts_photo ON contacts (photo_hash) WHERE photo_hash IS NOT NULL;
CREATE UNIQUE INDEX contacts_import ON contacts (import_source) WHERE import_source IS NOT NULL;
CREATE TABLE phones (
    contact_id INTEGER NOT NULL REFERENCES contacts(id) ON DELETE CASCADE,
    position INTEGER NOT NULL,
    raw TEXT NOT NULL,
    e164 TEXT,
    min_match TEXT NOT NULL,
    type INTEGER NOT NULL DEFAULT 0,
    pref INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX phones_contact ON phones (contact_id);
CREATE INDEX phones_e164 ON phones (e164) WHERE e164 IS NOT NULL;
CREATE INDEX phones_min_match ON phones (min_match);
CREATE TABLE emails (
    contact_id INTEGER NOT NULL REFERENCES contacts(id) ON DELETE CASCADE,
    position INTEGER NOT NULL,
    address TEXT NOT NULL,
    address_folded TEXT NOT NULL,
    type TEXT,
    pref INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX emails_contact ON emails (contact_id);
CREATE INDEX emails_folded ON emails (address_folded);
INSERT INTO accounts (id, kind, display_name, icon) VALUES (1, 'local', 'On the phone', 'smartphone');
INSERT INTO addressbooks (id, account_id, display_name) VALUES (1, 1, 'Contacts');
INSERT INTO meta (key, value) VALUES ('serial', 0), ('min_serial', 0), ('default_addressbook', 1), ('home_region', '');
INSERT INTO meta (key, value) VALUES ('schema_version', 1);
)sql";

// Version 2: outcome of the last synchronisation run of an account
// (sync_state: 0 ok, otherwise the failure state) and the note about
// conflicts it resolved.
static const char upgradeV2[] = R"sql(
ALTER TABLE accounts ADD COLUMN sync_state INTEGER NOT NULL DEFAULT 0;
ALTER TABLE accounts ADD COLUMN sync_note TEXT;
ALTER TABLE accounts ADD COLUMN sync_note_time INTEGER;
UPDATE meta SET value = 2 WHERE key = 'schema_version';
)sql";

bool configureWriter(Database &db)
{
    return db.exec("PRAGMA journal_mode = WAL;"
                   "PRAGMA synchronous = FULL;"
                   "PRAGMA foreign_keys = ON;"
                   "PRAGMA temp_store = MEMORY;"
                   "PRAGMA journal_size_limit = 4194304;"
                   "PRAGMA busy_timeout = 5000;");
}

bool configureReader(Database &db)
{
    return db.exec("PRAGMA query_only = 1;"
                   "PRAGMA temp_store = MEMORY;"
                   "PRAGMA busy_timeout = 2000;");
}

int version(Database &db)
{
    Statement exists(db, "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'meta'");
    if (exists.step() != Statement::Row) {
        return 0;
    }
    Statement q(db, "SELECT value FROM meta WHERE key = 'schema_version'");
    if (q.step() != Statement::Row) {
        return 0;
    }
    return int(q.int64(0));
}

bool createOrUpgrade(Database &db, QString *error)
{
    const int current = version(db);
    if (current == SchemaVersion) {
        return true;
    }
    if (current > SchemaVersion) {
        if (error) {
            *error = QStringLiteral("database schema %1 is newer than %2").arg(current).arg(SchemaVersion);
        }
        return false;
    }
    Transaction t(db);
    if (!t.isActive() || (current < 1 && !db.exec(createV1)) || (current < 2 && !db.exec(upgradeV2)) || !t.commit()) {
        if (error) {
            *error = db.errorText();
        }
        return false;
    }
    return true;
}

}
}
