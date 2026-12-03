// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include "store.h"

#include <QDBusContext>
#include <QObject>
#include <QTimer>

namespace ContactStore
{
class OnlineAccounts;
class SyncEngine;

/*
 * D-Bus interface io.github.masterxq.ContactStore1: the only way to change
 * the database. Reading happens directly in the clients.
 */
class Service : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "io.github.masterxq.ContactStore1")

public:
    // Without synchronised accounts the service ends after this idle time.
    static constexpr int DefaultIdleTimeout = 60;

    Service(Store &store, int idleTimeoutSeconds, QObject *parent = nullptr);

    // Registers object and name; false if another instance owns the name.
    // announceChanges: send Changed before taking the name (contacts were
    // written before the start, e.g. by an import).
    bool start(bool announceChanges = false);
    void notifyChanged();
    // Synchronisation and accounts; without them Sync and RequestAccount
    // fail with Unavailable.
    void setSync(SyncEngine *engine, OnlineAccounts *accounts);

public Q_SLOTS:
    Q_SCRIPTABLE qulonglong Create(qulonglong addressBook, const QByteArray &vcard);
    Q_SCRIPTABLE void Update(qulonglong id, const QByteArray &vcard, qulonglong expectedSerial);
    Q_SCRIPTABLE void Delete(qulonglong id);
    Q_SCRIPTABLE void SetDefaultAddressBook(qulonglong id);
    Q_SCRIPTABLE void SetAddressBookVisible(qulonglong id, bool visible);
    Q_SCRIPTABLE void SetAccountEnabled(qulonglong id, bool enabled);
    Q_SCRIPTABLE void SetHomeRegion(const QString &region);
    Q_SCRIPTABLE QList<QVariantMap> GetAccounts();
    Q_SCRIPTABLE QList<QVariantMap> GetAddressBooks();
    Q_SCRIPTABLE void Sync(qulonglong account);
    Q_SCRIPTABLE void RequestAccount(const QString &parentWindow);

Q_SIGNALS:
    Q_SCRIPTABLE void Changed(qulonglong serial);
    Q_SCRIPTABLE void AddressBooksChanged();
    Q_SCRIPTABLE void SyncStateChanged(qulonglong account, uint state, const QString &message);

private:
    void finish(const Store::Result &result);
    void contactWritten(const Store::Result &result, qint64 account);
    void reply(const QString &error, const QString &message);
    void idle();
    void updateMarker();

    Store &m_store;
    SyncEngine *m_sync = nullptr;
    OnlineAccounts *m_accounts = nullptr;
    QTimer m_idle;
};

}
