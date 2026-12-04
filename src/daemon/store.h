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

    // Accounts and address books as the D-Bus interface and the
    // synchronisation see them.
    struct Account {
        qint64 id = 0;
        QString kind;
        QString koaId;
        QString name;
        QString icon;
        bool enabled = true;
        qint64 syncInterval = 0; // seconds, 0 = default
        qint64 lastSync = 0;
        int syncState = 0; // outcome of the last run, 0 = success
        QString lastError;
        QString note;
        qint64 noteTime = 0;
    };
    QList<Account> accounts();
    Account account(qint64 id); // id 0 if there is none
    qint64 accountForKoaId(const QString &koaId);
    qint64 accountOfAddressBook(qint64 addressBook);
    qint64 accountOfContact(qint64 contact);
    Result setAccountName(qint64 id, const QString &name);
    // Outcome of a run: state 0 records a success at time, any other state
    // the failure with its message.
    Result setSyncOutcome(qint64 account, int state, const QString &message, qint64 time);
    Result setSyncNote(qint64 account, const QString &note, qint64 time);

    struct AddressBook {
        qint64 id = 0;
        qint64 account = 0;
        QString remoteUrl;
        QString name;
        bool readOnly = false;
        bool visible = true;
        QString syncToken;
        qint64 contacts = 0;
    };
    QList<AddressBook> addressBooks(qint64 account = 0); // 0 = all
    Result updateAddressBook(qint64 id, const QString &name, bool readOnly);
    // The server state the next run starts from (RFC 6578 sync token).
    Result setSyncToken(qint64 addressBook, const QString &syncToken, qint64 time);
    bool hasPendingUploads(qint64 addressBook);

    // Synchronisation: server state in, local changes out
    struct Pending {
        qint64 id = 0;
        QString href; // empty: not on the server yet
        QString etag;
        QByteArray vcard; // with photo; empty for a deletion
        QString uid;
        bool deleted = false;
        qint64 serial = 0; // state that is uploaded
    };
    QList<Pending> pendingUploads(qint64 addressBook);
    // Resources of an address book known locally (tombstones waiting for
    // their upload included): href -> etag.
    QHash<QString, QString> remoteEtags(qint64 addressBook);

    struct RemoteItem {
        QString href;
        QString etag;
        QByteArray vcard;
    };
    struct Note {
        qint64 id = 0;
        QString name;
        QString text; // what the merge could not keep, or what happened
    };
    // Local changes of an address book the server does not let us write:
    // contacts created here move to the local address book, changes and
    // deletions of server contacts are dropped and the server state is
    // fetched again (the sync token is cleared). One note per contact.
    Result settleReadOnly(qint64 addressBook, QList<Note> *notes);
    // Server changes and deletions of one address book in one transaction.
    // A local copy with changes not yet uploaded is merged with the server
    // state (VCard::merge against base_vcard) and stays marked for upload
    // against the new ETag; conflicts the merge resolved for the server, and
    // local deletions undone by a server change, are reported in notes.
    // A locally created contact not yet uploaded with the UID of a server
    // contact becomes that contact (merged without base).
    Result applyRemoteBatch(qint64 addressBook, const QList<RemoteItem> &items, const QStringList &deletions, QList<Note> *notes);
    // Single item forms of applyRemoteBatch, which fail with Conflict instead
    // of merging local changes.
    Result applyRemote(qint64 addressBook, const QString &href, const QString &etag, const QByteArray &vcard);
    Result applyRemoteDeletion(qint64 addressBook, const QString &href);
    // After a successful upload of the state with the given serial: href/etag
    // of the server copy, or a deletion done. A contact changed again since
    // then stays marked for upload.
    Result markUploaded(qint64 id, qint64 serial, const QString &href, const QString &etag);
    // The server lost the resource of a contact changed here: it is created
    // anew at the next upload.
    Result unlinkRemote(qint64 id);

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
    enum class RemoteMode {
        Strict, // a dirty local copy fails with Conflict
        Merge,
    };
    Result applyRemoteItem(qint64 addressBook, const RemoteItem &item, RemoteMode mode, QList<Note> *notes);
    Result applyRemoteDeletionItem(qint64 addressBook, const QString &href, bool *changed);
    bool writeServerState(qint64 id, qint64 addressBook, const QString &href, const QString &etag, const ParsedContact &c, qint64 serial);
    QByteArray fullVcard(const QString &vcard, const QString &photoHash);
    qint64 nextSerial();
    bool storePhoto(const ParsedContact &c, QString *hash);
    bool writeIndex(qint64 id, const ParsedContact &c);
    bool removeOrphanPhotos();
    // Computes the sort keys again when their definition changed.
    bool updateSortKeys();
    Result fail(Error error, const QString &message = QString());
    Result dbError();
    PhoneNumbers &phones();

    Database m_db;
    QString m_path;
    std::unique_ptr<PhoneNumbers> m_phones;
};

}
