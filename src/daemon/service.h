// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include "store.h"

#include <QDBusContext>
#include <QObject>
#include <QTimer>

namespace ContactStore
{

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
    bool start();
    void notifyChanged();

public Q_SLOTS:
    Q_SCRIPTABLE qulonglong Create(qulonglong addressBook, const QByteArray &vcard);
    Q_SCRIPTABLE void Update(qulonglong id, const QByteArray &vcard, qulonglong expectedSerial);
    Q_SCRIPTABLE void Delete(qulonglong id);
    Q_SCRIPTABLE void SetDefaultAddressBook(qulonglong id);
    Q_SCRIPTABLE void SetAddressBookVisible(qulonglong id, bool visible);
    Q_SCRIPTABLE void SetAccountEnabled(qulonglong id, bool enabled);
    Q_SCRIPTABLE void SetHomeRegion(const QString &region);

Q_SIGNALS:
    Q_SCRIPTABLE void Changed(qulonglong serial);
    Q_SCRIPTABLE void AddressBooksChanged();

private:
    void finish(const Store::Result &result);
    void idle();

    Store &m_store;
    QTimer m_idle;
};

}
