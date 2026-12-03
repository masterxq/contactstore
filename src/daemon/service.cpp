// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "service.h"
#include "schema.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusError>
#include <QDateTime>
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
    m_idle.setSingleShot(true);
    m_idle.setInterval(idleTimeoutSeconds * 1000);
    if (idleTimeoutSeconds > 0) {
        connect(&m_idle, &QTimer::timeout, this, &Service::idle);
    }
}

bool Service::start()
{
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.registerObject(QLatin1String(ObjectPath), this, QDBusConnection::ExportScriptableContents)) {
        return false;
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
    finish(r);
    return qulonglong(r.id);
}

void Service::Update(qulonglong id, const QByteArray &vcard, qulonglong expectedSerial)
{
    finish(m_store.update(qint64(id), vcard, qint64(expectedSerial)));
}

void Service::Delete(qulonglong id)
{
    finish(m_store.remove(qint64(id)));
}

void Service::SetDefaultAddressBook(qulonglong id)
{
    finish(m_store.setDefaultAddressBook(qint64(id)));
}

void Service::SetAddressBookVisible(qulonglong id, bool visible)
{
    finish(m_store.setAddressBookVisible(qint64(id), visible));
}

void Service::SetAccountEnabled(qulonglong id, bool enabled)
{
    finish(m_store.setAccountEnabled(qint64(id), enabled));
}

void Service::SetHomeRegion(const QString &region)
{
    finish(m_store.setHomeRegion(region));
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
