// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include "phone.h"
#include "sqlite.h"

#include <QHash>
#include <QList>
#include <QString>

#include <memory>

namespace ContactStore
{

// The narrow form of a contact that readers keep in memory.
struct ContactRow {
    qint64 id = 0;
    qint64 addressBookId = 0;
    qint64 serial = 0;
    bool deleted = false;
    QString displayName;
    QString primaryPhone;
    QString primaryEmail;
    QString photoHash;
    QString sortKey;
};

struct AddressBookInfo {
    qint64 id = 0;
    qint64 accountId = 0;
    QString name;
    QString accountKind;
    QString accountName;
    QString accountIcon;
    bool readOnly = false;
    bool visible = true; // address book visible and account enabled
};

/*
 * Read-only access to the database for clients (the KPeople plugin). Never
 * writes, never holds a transaction open between calls.
 */
class Reader
{
public:
    enum class State {
        Open,
        Missing, // no database yet: nothing was ever written
        SchemaMismatch,
        Failed,
    };

    State open(const QString &path);
    State state() const
    {
        return m_state;
    }
    bool isOpen() const
    {
        return m_state == State::Open;
    }

    // Snapshot of all visible contacts and the serial it belongs to, read in
    // one transaction.
    bool loadAll(QList<ContactRow> *rows, qint64 *serial);
    // One contact, also a tombstone. False if there is no such row.
    bool contact(qint64 id, ContactRow *row);
    // Rows changed after the given serial, tombstones included. False if
    // tombstones newer than that serial were already purged: reload then.
    bool changedSince(qint64 serial, QList<ContactRow> *rows, qint64 *newSerial);

    qint64 currentSerial();
    // All address books; false (and books untouched) if they could not be read.
    bool addressBooks(QHash<qint64, AddressBookInfo> *books);
    qint64 defaultAddressBook();

    // Full vCard with the original photo embedded, empty if not found.
    QByteArray vcard(qint64 id);
    QStringList phoneNumbers(qint64 id);
    QStringList emails(qint64 id);
    // Thumbnail bytes for lists, the original if it needed no thumbnail.
    QByteArray thumbnail(const QString &hash);

    // Contacts with this number: same E.164 form, otherwise same last digits
    // and a libphonenumber match.
    QList<qint64> findByPhone(const QString &number);
    QList<qint64> findByEmail(const QString &address);

    QString homeRegion();

private:
    Database m_db;
    State m_state = State::Missing;
    std::unique_ptr<PhoneNumbers> m_phones;
};

}
