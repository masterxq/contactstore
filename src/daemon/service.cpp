// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "service.h"
#include "onlineaccounts.h"
#include "schema.h"
#include "sync.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusError>
#include <QDBusMetaType>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>

Q_LOGGING_CATEGORY(CONTACTSTORED, "contactstored", QtInfoMsg)

namespace ContactStore
{

namespace
{
QString errorName(Store::Error error)
{
    const char *name = "Failed";
    switch (error) {
    case Store::Error::None:
    case Store::Error::Failed:
        break;
    case Store::Error::DiskFull:
        name = "DiskFull";
        break;
    case Store::Error::Conflict:
        name = "Conflict";
        break;
    case Store::Error::ReadOnly:
        name = "ReadOnly";
        break;
    case Store::Error::NotFound:
        name = "NotFound";
        break;
    case Store::Error::Invalid:
        name = "Invalid";
        break;
    }
    return QLatin1String(Interface) + QLatin1String(".Error.") + QLatin1String(name);
}
}

Service::Service(Store &store, int idleTimeoutSeconds, QObject *parent)
    : QObject(parent)
    , m_store(store)
{
    qDBusRegisterMetaType<QList<QVariantMap>>();
    m_idle.setSingleShot(true);
    m_idle.setInterval(idleTimeoutSeconds * 1000);
    if (idleTimeoutSeconds > 0) {
        connect(&m_idle, &QTimer::timeout, this, &Service::idle);
    }
}

bool Service::start(bool announceChanges)
{
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.registerObject(QLatin1String(ObjectPath), this, QDBusConnection::ExportScriptableContents)) {
        return false;
    }
    if (announceChanges) {
        notifyChanged();
    }
    if (!bus.registerService(QLatin1String(ServiceName))) {
        qCWarning(CONTACTSTORED) << "cannot own" << ServiceName << bus.lastError().message();
        return false;
    }
    m_idle.start();
    return true;
}

void Service::notifyChanged()
{
    Q_EMIT Changed(m_store.serial());
}

void Service::setSync(SyncEngine *engine, OnlineAccounts *accounts)
{
    m_sync = engine;
    m_accounts = accounts;
    connect(engine, &SyncEngine::stateChanged, this, [this](qint64 account, uint state, const QString &message) {
        Q_EMIT SyncStateChanged(qulonglong(account), state, message);
    });
    connect(engine, &SyncEngine::contactsChanged, this, &Service::notifyChanged);
    connect(engine, &SyncEngine::addressBooksChanged, this, [this] {
        updateMarker();
        Q_EMIT AddressBooksChanged();
    });
    connect(accounts, &OnlineAccounts::accountsChanged, this, [this] {
        updateMarker();
        Q_EMIT AddressBooksChanged();
    });
    updateMarker();
}

// The file tells the session start whether the service has accounts to
// follow (contactstore-session.service).
void Service::updateMarker()
{
    const QString marker = QFileInfo(databasePath()).absolutePath() + QLatin1String("/sync-accounts");
    if (m_store.hasSyncAccounts()) {
        if (!QFile::exists(marker)) {
            QFile f(marker);
            if (!f.open(QIODevice::WriteOnly)) {
                qCWarning(CONTACTSTORED) << "cannot write" << marker;
            }
        }
    } else {
        QFile::remove(marker);
    }
}

void Service::reply(const QString &error, const QString &message)
{
    if (calledFromDBus()) {
        sendErrorReply(QLatin1String(Interface) + QLatin1String(".Error.") + error, message);
    }
}

void Service::contactWritten(const Store::Result &result, qint64 account)
{
    finish(result);
    if (result.ok() && m_sync) {
        m_sync->localChange(account);
    }
}

void Service::finish(const Store::Result &result)
{
    m_idle.start();
    if (!result.ok()) {
        if (result.error == Store::Error::DiskFull || result.error == Store::Error::Failed) {
            qCWarning(CONTACTSTORED) << errorName(result.error) << result.message;
        }
        if (calledFromDBus()) {
            sendErrorReply(errorName(result.error), result.message);
        }
        return;
    }
    if (result.changedContacts) {
        notifyChanged();
    }
    if (result.changedAddressBooks) {
        Q_EMIT AddressBooksChanged();
    }
}

qulonglong Service::Create(qulonglong addressBook, const QByteArray &vcard)
{
    const Store::Result r = m_store.create(qint64(addressBook), vcard);
    contactWritten(r, r.ok() ? m_store.accountOfContact(r.id) : 0);
    return qulonglong(r.id);
}

void Service::Update(qulonglong id, const QByteArray &vcard, qulonglong expectedSerial)
{
    contactWritten(m_store.update(qint64(id), vcard, qint64(expectedSerial)), m_store.accountOfContact(qint64(id)));
}

void Service::Delete(qulonglong id)
{
    contactWritten(m_store.remove(qint64(id)), m_store.accountOfContact(qint64(id)));
}

void Service::SetDefaultAddressBook(qulonglong id)
{
    const qint64 before = m_store.defaultAddressBook();
    const Store::Result r = m_store.setDefaultAddressBook(qint64(id));
    if (r.ok() && before != qint64(id)) {
        // Only users change the default; the log tells which program asked.
        const uint pid = calledFromDBus() ? connection().interface()->servicePid(message().service()).value() : 0;
        qCInfo(CONTACTSTORED) << "default address book" << before << "->" << id << "by pid" << pid;
    }
    finish(r);
}

void Service::SetAddressBookVisible(qulonglong id, bool visible)
{
    finish(m_store.setAddressBookVisible(qint64(id), visible));
}

void Service::SetAccountEnabled(qulonglong id, bool enabled)
{
    finish(m_store.setAccountEnabled(qint64(id), enabled));
    updateMarker();
    if (enabled && m_sync) {
        m_sync->requestSync(qint64(id));
    }
}

void Service::SetHomeRegion(const QString &region)
{
    finish(m_store.setHomeRegion(region));
}

QList<QVariantMap> Service::GetAccounts()
{
    m_idle.start();
    QList<QVariantMap> out;
    const QList<Store::Account> accounts = m_store.accounts();
    for (const Store::Account &a : accounts) {
        const bool synced = a.kind != QLatin1String("local") && m_sync;
        out.append({
            {QStringLiteral("id"), qulonglong(a.id)},
            {QStringLiteral("kind"), a.kind},
            {QStringLiteral("name"), a.name},
            {QStringLiteral("icon"), a.icon},
            {QStringLiteral("enabled"), a.enabled},
            {QStringLiteral("state"), synced ? uint(m_sync->state(a.id)) : uint(a.syncState)},
            {QStringLiteral("message"), synced ? m_sync->message(a.id) : a.lastError},
            {QStringLiteral("lastSync"), qlonglong(a.lastSync)},
            {QStringLiteral("note"), a.note},
            {QStringLiteral("noteTime"), qlonglong(a.noteTime)},
        });
    }
    return out;
}

QList<QVariantMap> Service::GetAddressBooks()
{
    m_idle.start();
    QList<QVariantMap> out;
    const qint64 defaultBook = m_store.defaultAddressBook();
    const QList<Store::AddressBook> books = m_store.addressBooks();
    for (const Store::AddressBook &b : books) {
        out.append({
            {QStringLiteral("id"), qulonglong(b.id)},
            {QStringLiteral("account"), qulonglong(b.account)},
            {QStringLiteral("name"), b.name},
            {QStringLiteral("readOnly"), b.readOnly},
            {QStringLiteral("visible"), b.visible},
            {QStringLiteral("isDefault"), b.id == defaultBook},
            {QStringLiteral("contacts"), uint(b.contacts)},
            {QStringLiteral("error"), m_sync ? m_sync->addressBookError(b.id) : QString()},
        });
    }
    return out;
}

void Service::Sync(qulonglong account)
{
    m_idle.start();
    if (account == qulonglong(LocalAccountId)) {
        reply(QStringLiteral("Invalid"), QStringLiteral("the local account is not synchronised"));
        return;
    }
    if (!m_sync) {
        reply(QStringLiteral("Unavailable"), QStringLiteral("no synchronisation in this service"));
        return;
    }
    if (!m_sync->requestSync(qint64(account))) {
        reply(QStringLiteral("NotFound"), QStringLiteral("no synchronised account %1").arg(account));
    }
}

void Service::RequestAccount(const QString &parentWindow)
{
    m_idle.start();
    QString error = QStringLiteral("no KOnlineAccounts support in this service");
    if (!m_accounts || !m_accounts->requestAccount(parentWindow, &error)) {
        reply(QStringLiteral("Unavailable"), error);
    }
}

void Service::idle()
{
    if (m_store.hasSyncAccounts()) {
        return;
    }
    m_store.purgeTombstones(QDateTime::currentSecsSinceEpoch());
    m_store.checkpoint();
    // Calls that arrive after the name is released start a new instance;
    // those already queued for this one are still answered.
    QDBusConnection::sessionBus().unregisterService(QLatin1String(ServiceName));
    QCoreApplication::processEvents();
    qCInfo(CONTACTSTORED) << "idle, exiting";
    QCoreApplication::quit();
}

}

#include "moc_service.cpp"
