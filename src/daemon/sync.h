// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include "store.h"

#include <QHash>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QTimer>

namespace ContactStore
{
class OnlineAccounts;
class SyncRun;
class WakeMonitor;

/*
 * Two-way CardDAV synchronisation of the accounts from KOnlineAccounts. Runs
 * only while the user is at the device (WakeMonitor) and the network is up:
 * a request at another time waits, a running synchronisation stops when that
 * changes. It never keeps the system awake and sets no wakeups. One account
 * at a time.
 *
 * Triggers: becoming awake (after a delay, for accounts whose last run is
 * older than their interval), the interval while awake, local changes
 * (debounced), an explicit request, a new account.
 */
class SyncEngine : public QObject
{
    Q_OBJECT

public:
    // Values of SyncStateChanged and GetAccounts.
    enum State : uint {
        Idle = 0,
        Waiting = 1,
        Running = 2,
        Failed = 3,
        DiskFull = 4,
        AuthFailed = 5,
    };

    struct Settings {
        int awakeDelayMs = 10000; // after the user came back
        int changeDelayMs = 5000; // after the last local change
        qint64 interval = 15 * 60; // seconds between runs while awake
        qint64 discoveryInterval = 6 * 3600; // seconds between address book lookups
        qint64 reserve = 32 * 1024 * 1024; // free bytes needed to take over server data
        int batchSize = 50; // vCards per multiget and transaction
        int requestTimeoutMs = 60000;
        bool followNetwork = true; // wait for QNetworkInformation reachability
    };

    SyncEngine(Store &store, OnlineAccounts &accounts, WakeMonitor &wake, QObject *parent = nullptr);
    ~SyncEngine() override;

    void setSettings(const Settings &settings);
    const Settings &settings() const
    {
        return m_settings;
    }

    State state(qint64 account) const;
    QString message(qint64 account) const;
    // Why the last run could not synchronise the address book; empty if it
    // worked or did not run since the service started.
    QString addressBookError(qint64 addressBook) const;

    // 0 = all enabled synchronised accounts. False if there is no such account.
    bool requestSync(qint64 account);
    // Contacts of the account changed here.
    void localChange(qint64 account);

Q_SIGNALS:
    void stateChanged(qint64 account, uint state, const QString &message);
    void contactsChanged();
    void addressBooksChanged();

private:
    friend class SyncRun;

    struct Status {
        State state = Idle;
        QString message;
    };

    bool canRun() const;
    bool isOnline() const;
    void setState(qint64 account, State state, const QString &message = QString());
    void enqueue(qint64 account, bool discover);
    void enqueueDue();
    void kick();
    void abort(State newState);
    void runFinished(State state, const QString &message, const QList<Store::Note> &notes);
    void onAwakeChanged(bool awake);
    void onAccountRemoved(qint64 account);
    void onAccessLost(qint64 account);
    bool isSyncAccount(qint64 account);

    Store &m_store;
    OnlineAccounts &m_accounts;
    WakeMonitor &m_wake;
    Settings m_settings;
    QHash<qint64, Status> m_status;
    QList<qint64> m_pending;
    QHash<qint64, bool> m_discover; // pending account -> look up address books
    QHash<qint64, qint64> m_lastAttempt;
    QHash<qint64, qint64> m_lastDiscovery;
    QHash<qint64, QString> m_bookErrors; // address book -> error of the last run
    QList<qint64> m_changed;
    QPointer<SyncRun> m_run;
    qint64 m_runAccount = 0;
    QTimer m_awakeTimer;
    QTimer m_intervalTimer;
    QTimer m_changeTimer;
};

}
