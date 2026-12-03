// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include "phone.h"
#include "sqlite.h"
#include "vcard.h"

#include <QHash>
#include <QList>
#include <QString>

#include <memory>

namespace ContactStore
{

/*
 * The writing side of the database, used only by contactstored. Every public
 * call is one transaction: it either commits completely or leaves the
 * database as it was (also on a full disk).
 */
class Store
{
public:
    enum class Error {
        None,
        DiskFull,
        Conflict,
        ReadOnly,
        NotFound,
        Invalid,
        Failed,
    };

    struct Result {
        Error error = Error::None;
        QString message;
        qint64 id = 0;
        bool changedContacts = false; // meta.serial moved
        bool changedAddressBooks = false;

        bool ok() const
        {
            return error == Error::None;
        }
    };

    // Longest side of the list thumbnail in pixels.
    static constexpr int ThumbnailSize = 256;
    // Tombstones not needed for an upload are purged after this time.
    static constexpr qint64 TombstoneLifetime = 7 * 24 * 3600;

    bool open(const QString &path, QString *error);
    Database &database()
    {
        return m_db;
    }

    qint64 serial();
    qint64 defaultAddressBook();
    QString homeRegion();

    // Application interface
    Result create(qint64 addressBook, const QByteArray &vcard); // 0 = default address book
    Result update(qint64 id, const QByteArray &vcard, qint64 expectedSerial); // expectedSerial 0 = unchecked
    Result remove(qint64 id);
    Result setDefaultAddressBook(qint64 id);
    Result setAddressBookVisible(qint64 id, bool visible);
    Result setAccountEnabled(qint64 id, bool enabled);
    Result setHomeRegion(const QString &region);

    // Accounts and address books (synchronisation, KOnlineAccounts)
    Result addAccount(const QString &kind, const QString &koaId, const QString &name, const QString &icon);
    // Removes the account and its contacts locally; nothing is uploaded.
    Result removeAccount(qint64 id);
    Result addAddressBook(qint64 account, const QString &remoteUrl, const QString &name, bool readOnly);
    Result removeAddressBook(qint64 id);
    bool hasSyncAccounts();

    // Synchronisation: server state in, local changes out
    struct Pending {
        qint64 id = 0;
        QString href; // empty: not on the server yet
        QString etag;
        QByteArray vcard; // with photo; empty for a deletion
        bool deleted = false;
        qint64 serial = 0; // state that is uploaded
    };
    QList<Pending> pendingUploads(qint64 addressBook);
    // Inserts or replaces the contact stored under href. Conflict if the local
    // copy has changes that are not uploaded.
    Result applyRemote(qint64 addressBook, const QString &href, const QString &etag, const QByteArray &vcard);
    Result applyRemoteDeletion(qint64 addressBook, const QString &href);
    // After a successful upload of the state with the given serial: href/etag
    // of the server copy, or a deletion done. A contact changed again since
    // then stays marked for upload.
    Result markUploaded(qint64 id, qint64 serial, const QString &href, const QString &etag);

    // Import (kpeoplevcard): all cards in one transaction, skipping sources
    // already imported. Returns the ids by source.
    struct ImportItem {
        QString source;
        QByteArray vcard;
    };
    Result importContacts(qint64 addressBook, const QList<ImportItem> &items, QHash<QString, qint64> *ids);
    qint64 idForImportSource(const QString &source);

    QString meta(const QString &key);
    bool setMeta(const QString &key, const QString &value);

    // Free space on the file system of the database is above this reserve.
    bool hasFreeSpace(qint64 reserve) const;
    // Removes tombstones that no upload needs, older than TombstoneLifetime.
    void purgeTombstones(qint64 now);
    // WAL checkpoint, truncating the WAL file.
    void checkpoint();

private:
    struct AddressBookState {
        bool exists = false;
        bool readOnly = false;
        bool local = false;
    };
    AddressBookState addressBookState(qint64 id);
    qint64 nextSerial();
    bool storePhoto(const ParsedContact &c, QString *hash);
    bool writeIndex(qint64 id, const ParsedContact &c);
    bool removeOrphanPhotos();
    Result fail(Error error, const QString &message = QString());
    Result dbError();
    PhoneNumbers &phones();

    Database m_db;
    QString m_path;
    std::unique_ptr<PhoneNumbers> m_phones;
};

}
