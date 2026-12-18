// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <QDBusConnection>
#include <QDBusObjectPath>
#include <QObject>
#include <QUrl>

#include <functional>

class QDBusServiceWatcher;

namespace ContactStore
{
class Store;

/*
 * The accounts of KOnlineAccounts (org.kde.KOnlineAccounts) that offer
 * CardDAV and that the user allowed the contact service to use. The service
 * registers as the application io.github.masterxq.contactstore. Accounts
 * appear in the store when access is granted and leave it, with their
 * contacts and without touching the server, when KOnlineAccounts removes
 * them. Credentials are read for every run and not kept.
 */
class OnlineAccounts : public QObject
{
    Q_OBJECT

public:
    static constexpr char AppId[] = "io.github.masterxq.contactstore";

    struct Credentials {
        enum class Error {
            None,
            AccessDenied, // access not granted (any more)
            Unavailable, // KOnlineAccounts not running, account gone, no answer
        };
        Error error = Error::None;
        QString message;
        QUrl url; // CardDAV URL with user name and password
        QString userName;
    };

    OnlineAccounts(Store &store, const QDBusConnection &bus, QObject *parent = nullptr);

    bool isAvailable() const;
    // Lists the accounts again (also done whenever KOnlineAccounts appears
    // or grants access).
    void reconcile();
    void credentials(qint64 account, std::function<void(const Credentials &)> done);
    // Lets the user pick or create a CardDAV account in KOnlineAccounts.
    bool requestAccount(const QString &parentWindow, QString *error);

Q_SIGNALS:
    void accountAdded(qint64 account);
    void accountRemoved(qint64 account);
    // The account exists in KOnlineAccounts, but the service may not use it.
    void accessLost(qint64 account);
    void accountsChanged();

private Q_SLOTS:
    void onAccessGranted();
    void onAccountRemoved(const QDBusObjectPath &path);
    void onAccountChanged(const QDBusObjectPath &path);

private:
    void listAccounts();
    void checkAccount(const QString &path, bool listed);
    void removeLocal(qint64 account);
    QString pathOf(const QString &koaId) const;

    Store &m_store;
    QDBusConnection m_bus;
    QDBusServiceWatcher *m_watcher = nullptr;
    bool m_available = false;
};

}
