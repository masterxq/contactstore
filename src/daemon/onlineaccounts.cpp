// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "onlineaccounts.h"
#include "store.h"

#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusServiceWatcher>
#include <QDBusUnixFileDescriptor>
#include <QDBusVariant>
#include <QLoggingCategory>

#include <poll.h>
#include <unistd.h>

#include <memory>

Q_DECLARE_LOGGING_CATEGORY(CONTACTSTORED)

namespace ContactStore
{

namespace
{
const QString Service = QStringLiteral("org.kde.KOnlineAccounts");
const QString ManagerPath = QStringLiteral("/org/kde/KOnlineAccounts");
const QString ManagerInterface = QStringLiteral("org.kde.KOnlineAccounts.Manager");
const QString AccountInterface = QStringLiteral("org.kde.KOnlineAccounts.Account");
const QString CardDavInterface = QStringLiteral("org.kde.KOnlineAccounts.CardDAV");
const QString AccountsPrefix = QStringLiteral("/org/kde/KOnlineAccounts/Accounts/");
const QString Properties = QStringLiteral("org.freedesktop.DBus.Properties");
const QString CardDavType = QStringLiteral("carddav");

QDBusMessage propertyGet(const QString &path, const QString &interface, const QString &name)
{
    QDBusMessage get = QDBusMessage::createMethodCall(Service, path, Properties, QStringLiteral("Get"));
    get.setArguments({interface, name});
    return get;
}

// The password arrives through a pipe; it is short and written at once.
bool readAll(int fd, QByteArray *out)
{
    char buffer[4096];
    for (;;) {
        pollfd p{fd, POLLIN, 0};
        if (poll(&p, 1, 5000) <= 0) {
            return false;
        }
        const ssize_t n = read(fd, buffer, sizeof buffer);
        if (n < 0) {
            return false;
        }
        if (n == 0) {
            return true;
        }
        out->append(buffer, n);
    }
}

bool isUnknownObject(const QDBusError &error)
{
    return error.type() == QDBusError::UnknownObject || error.type() == QDBusError::UnknownInterface;
}
}

OnlineAccounts::OnlineAccounts(Store &store, const QDBusConnection &bus, QObject *parent)
    : QObject(parent)
    , m_store(store)
    , m_bus(bus)
{
    // The signal is addressed to the application; at the creation of an
    // account it comes without arguments.
    m_bus.connect(Service, ManagerPath, ManagerInterface, QStringLiteral("accountAccessGranted"), this, SLOT(onAccessGranted()));
    m_bus.connect(Service, ManagerPath, ManagerInterface, QStringLiteral("accountRemoved"), this, SLOT(onAccountRemoved(QDBusObjectPath)));
    m_bus.connect(Service, ManagerPath, ManagerInterface, QStringLiteral("accountChanged"), this, SLOT(onAccountChanged(QDBusObjectPath)));
    m_watcher = new QDBusServiceWatcher(Service, m_bus, QDBusServiceWatcher::WatchForOwnerChange, this);
    connect(m_watcher, &QDBusServiceWatcher::serviceOwnerChanged, this, [this](const QString &, const QString &, const QString &owner) {
        m_available = !owner.isEmpty();
        if (m_available) {
            reconcile();
        }
    });
    m_available = m_bus.interface() && m_bus.interface()->isServiceRegistered(Service);
    if (m_available) {
        reconcile();
    }
}

bool OnlineAccounts::isAvailable() const
{
    return m_available;
}

QString OnlineAccounts::pathOf(const QString &koaId) const
{
    return AccountsPrefix + koaId;
}

void OnlineAccounts::reconcile()
{
    // KOnlineAccounts knows applications by their connection; it forgets
    // them when it restarts. Registering again is harmless.
    QDBusMessage reg = QDBusMessage::createMethodCall(Service, ManagerPath, ManagerInterface, QStringLiteral("registerApp"));
    reg.setArguments({QString::fromLatin1(AppId)});
    auto *watcher = new QDBusPendingCallWatcher(m_bus.asyncCall(reg), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *w) {
        w->deleteLater();
        if (w->isError()) {
            qCWarning(CONTACTSTORED) << "KOnlineAccounts: registerApp failed:" << w->error().message();
            return;
        }
        listAccounts();
    });
}

void OnlineAccounts::listAccounts()
{
    auto *watcher = new QDBusPendingCallWatcher(m_bus.asyncCall(propertyGet(ManagerPath, ManagerInterface, QStringLiteral("accounts"))), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *w) {
        w->deleteLater();
        const QDBusPendingReply<QDBusVariant> reply = *w;
        if (reply.isError()) {
            qCWarning(CONTACTSTORED) << "KOnlineAccounts: cannot list accounts:" << reply.error().message();
            return;
        }
        QList<QDBusObjectPath> paths;
        reply.value().variant().value<QDBusArgument>() >> paths;
        QStringList listed;
        for (const QDBusObjectPath &p : std::as_const(paths)) {
            listed.append(p.path());
            checkAccount(p.path(), true);
        }
        // Accounts known here but not listed: removed while the service did
        // not run, or access withdrawn.
        const QList<Store::Account> accounts = m_store.accounts();
        for (const Store::Account &a : accounts) {
            if (a.kind == QLatin1String("carddav") && !a.koaId.isEmpty() && !listed.contains(pathOf(a.koaId))) {
                checkAccount(pathOf(a.koaId), false);
            }
        }
    });
}

void OnlineAccounts::checkAccount(const QString &path, bool listed)
{
    QDBusMessage getAll = QDBusMessage::createMethodCall(Service, path, Properties, QStringLiteral("GetAll"));
    getAll.setArguments({AccountInterface});
    auto *watcher = new QDBusPendingCallWatcher(m_bus.asyncCall(getAll), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, path, listed](QDBusPendingCallWatcher *w) {
        w->deleteLater();
        const QDBusPendingReply<QVariantMap> reply = *w;
        const QString koaId = path.mid(AccountsPrefix.size());
        const qint64 local = m_store.accountForKoaId(koaId);
        if (reply.isError()) {
            if (local && isUnknownObject(reply.error())) {
                qCInfo(CONTACTSTORED) << "KOnlineAccounts account" << koaId << "is gone";
                removeLocal(local);
            }
            return;
        }
        if (!listed) {
            if (local) {
                Q_EMIT accessLost(local);
            }
            return;
        }
        const QVariantMap props = reply.value();
        const bool offersContacts = props.value(QStringLiteral("types")).toStringList().contains(CardDavType);
        if (local && !offersContacts && props.contains(QStringLiteral("types"))) {
            // Contacts were switched off for the account in the settings.
            qCInfo(CONTACTSTORED) << "KOnlineAccounts account" << koaId << "no longer offers contacts - removing them here";
            removeLocal(local);
            return;
        }
        if (!offersContacts || local) {
            return;
        }
        const Store::Result r = m_store.addAccount(QStringLiteral("carddav"),
                                                   koaId,
                                                   props.value(QStringLiteral("displayName")).toString(),
                                                   props.value(QStringLiteral("icon")).toString());
        if (!r.ok()) {
            qCWarning(CONTACTSTORED) << "cannot add account" << koaId << r.message;
            return;
        }
        qCInfo(CONTACTSTORED) << "CardDAV account" << koaId << "added as" << r.id;
        Q_EMIT accountsChanged();
        Q_EMIT accountAdded(r.id);
    });
}

void OnlineAccounts::removeLocal(qint64 account)
{
    const Store::Result r = m_store.removeAccount(account);
    if (!r.ok()) {
        qCWarning(CONTACTSTORED) << "cannot remove account" << account << r.message;
        return;
    }
    Q_EMIT accountRemoved(account);
    Q_EMIT accountsChanged();
}

void OnlineAccounts::onAccessGranted()
{
    listAccounts();
}

void OnlineAccounts::onAccountChanged(const QDBusObjectPath &path)
{
    if (path.path().startsWith(AccountsPrefix)) {
        listAccounts();
    }
}

void OnlineAccounts::onAccountRemoved(const QDBusObjectPath &path)
{
    const QString p = path.path();
    if (!p.startsWith(AccountsPrefix)) {
        return;
    }
    const qint64 local = m_store.accountForKoaId(p.mid(AccountsPrefix.size()));
    if (local) {
        qCInfo(CONTACTSTORED) << "KOnlineAccounts removed account" << p << "- removing its contacts here";
        removeLocal(local);
    }
}

void OnlineAccounts::credentials(qint64 account, std::function<void(const Credentials &)> done)
{
    const QString koaId = m_store.account(account).koaId;
    if (!m_available || koaId.isEmpty()) {
        done({Credentials::Error::Unavailable, QStringLiteral("KOnlineAccounts is not running"), {}, {}});
        return;
    }
    const QString path = pathOf(koaId);
    struct State {
        Credentials c;
        int outstanding = 3;
        QString url;
        QByteArray password;
        std::function<void(const Credentials &)> done;
    };
    auto state = std::make_shared<State>();
    state->done = std::move(done);

    auto finish = [state](const QDBusError &error) {
        if (error.isValid() && state->c.error == Credentials::Error::None) {
            const bool denied = error.type() == QDBusError::AccessDenied;
            state->c.error = denied ? Credentials::Error::AccessDenied : Credentials::Error::Unavailable;
            state->c.message = QStringLiteral("KOnlineAccounts: ") + error.message();
        }
        if (--state->outstanding > 0) {
            return;
        }
        if (state->c.error == Credentials::Error::None && (state->url.isEmpty() || state->c.userName.isEmpty())) {
            state->c.error = Credentials::Error::AccessDenied;
            state->c.message = QStringLiteral("KOnlineAccounts gave no CardDAV URL or user name");
        }
        if (state->c.error == Credentials::Error::None) {
            QUrl url(state->url);
            url.setUserName(state->c.userName);
            url.setPassword(QString::fromUtf8(state->password));
            state->c.url = url;
        }
        state->password.fill(0);
        state->password.clear();
        state->done(state->c);
    };

    for (const char *name : {"url", "username"}) {
        auto *watcher = new QDBusPendingCallWatcher(m_bus.asyncCall(propertyGet(path, CardDavInterface, QString::fromLatin1(name))), this);
        const bool isUrl = qstrcmp(name, "url") == 0;
        connect(watcher, &QDBusPendingCallWatcher::finished, this, [state, finish, isUrl](QDBusPendingCallWatcher *w) {
            w->deleteLater();
            const QDBusPendingReply<QDBusVariant> reply = *w;
            if (!reply.isError()) {
                (isUrl ? state->url : state->c.userName) = reply.value().variant().toString();
            }
            finish(reply.isError() ? reply.error() : QDBusError());
        });
    }
    const QDBusMessage call = QDBusMessage::createMethodCall(Service, path, CardDavInterface, QStringLiteral("password"));
    auto *watcher = new QDBusPendingCallWatcher(m_bus.asyncCall(call), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [state, finish](QDBusPendingCallWatcher *w) {
        w->deleteLater();
        const QDBusPendingReply<QDBusUnixFileDescriptor> reply = *w;
        if (reply.isError()) {
            finish(reply.error());
            return;
        }
        if (!readAll(reply.value().fileDescriptor(), &state->password)) {
            finish(QDBusError(QDBusError::Failed, QStringLiteral("cannot read the password")));
            return;
        }
        finish(QDBusError());
    });
}

bool OnlineAccounts::requestAccount(const QString &parentWindow, QString *error)
{
    if (!m_available) {
        *error = QStringLiteral("KOnlineAccounts is not running");
        return false;
    }
    QDBusMessage call = QDBusMessage::createMethodCall(Service, ManagerPath, ManagerInterface, QStringLiteral("requestAccount"));
    call.setArguments({QStringList{CardDavType}, parentWindow});
    m_bus.asyncCall(call);
    return true;
}

}

#include "moc_onlineaccounts.cpp"
