// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "wakemonitor.h"

#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusServiceWatcher>
#include <QDBusVariant>
#include <QLoggingCategory>

Q_DECLARE_LOGGING_CATEGORY(CONTACTSTORED)

namespace ContactStore
{

namespace
{
const QString PowerDevilService = QStringLiteral("org.kde.Solid.PowerManagement");
const QString PowerDevilPath = QStringLiteral("/org/kde/Solid/PowerManagement");
const QString WakeStateInterface = QStringLiteral("org.kde.Solid.PowerManagement.WakeState");
const QString ScreenSaverService = QStringLiteral("org.freedesktop.ScreenSaver");
const QString ScreenSaverPath = QStringLiteral("/org/freedesktop/ScreenSaver");
const QString ScreenSaverInterface = QStringLiteral("org.freedesktop.ScreenSaver");
constexpr uint Awake = 0;
}

WakeMonitor::WakeMonitor(const QDBusConnection &session, const QDBusConnection &system, QObject *parent)
    : QObject(parent)
    , m_session(session)
    , m_system(system)
{
    if (m_system.isConnected()) {
        m_system.connect(QStringLiteral("org.freedesktop.login1"),
                         QStringLiteral("/org/freedesktop/login1"),
                         QStringLiteral("org.freedesktop.login1.Manager"),
                         QStringLiteral("PrepareForSleep"),
                         this,
                         SLOT(onPrepareForSleep(bool)));
    }
    m_session.connect(ScreenSaverService, QString(), ScreenSaverInterface, QStringLiteral("ActiveChanged"), this, SLOT(onScreenSaverActiveChanged(bool)));
    queryScreenSaver();

#ifdef TUXLING
    m_session.connect(PowerDevilService, PowerDevilPath, WakeStateInterface, QStringLiteral("StateChanged"), this, SLOT(onWakeStateChanged(uint, QString, qulonglong)));
    m_powerDevil = new QDBusServiceWatcher(PowerDevilService, m_session, QDBusServiceWatcher::WatchForOwnerChange, this);
    connect(m_powerDevil, &QDBusServiceWatcher::serviceOwnerChanged, this, [this](const QString &, const QString &, const QString &owner) {
        if (owner.isEmpty()) {
            m_source = Source::Fallback;
            evaluate();
        } else {
            queryWakeState();
        }
    });
    queryWakeState();
#endif
    evaluate();
}

void WakeMonitor::queryWakeState()
{
    m_querying = true;
    QDBusMessage get = QDBusMessage::createMethodCall(PowerDevilService, PowerDevilPath, QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"));
    get.setArguments({WakeStateInterface, QStringLiteral("State")});
    auto *watcher = new QDBusPendingCallWatcher(m_session.asyncCall(get), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *w) {
        w->deleteLater();
        const QDBusPendingReply<QDBusVariant> reply = *w;
        m_querying = false;
        if (reply.isError()) {
            // No PowerDevil, or one without the wake state.
            m_source = Source::Fallback;
        } else {
            m_source = Source::WakeState;
            m_wakeState = reply.value().variant().toUInt();
        }
        evaluate();
    });
}

void WakeMonitor::queryScreenSaver()
{
    const QDBusMessage call = QDBusMessage::createMethodCall(ScreenSaverService, ScreenSaverPath, ScreenSaverInterface, QStringLiteral("GetActive"));
    auto *watcher = new QDBusPendingCallWatcher(m_session.asyncCall(call), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *w) {
        w->deleteLater();
        const QDBusPendingReply<bool> reply = *w;
        // Without a screen saver service nothing is ever locked.
        m_locked = !reply.isError() && reply.value();
        m_resumed = false;
        evaluate();
    });
}

void WakeMonitor::onWakeStateChanged(uint state, const QString &reason, qulonglong sequence)
{
    Q_UNUSED(reason)
    Q_UNUSED(sequence)
    m_source = Source::WakeState;
    m_wakeState = state;
    evaluate();
}

void WakeMonitor::onPrepareForSleep(bool start)
{
    m_sleeping = start;
    if (!start) {
        m_resumed = true;
        queryScreenSaver();
    }
    evaluate();
}

void WakeMonitor::onScreenSaverActiveChanged(bool active)
{
    m_locked = active;
    m_resumed = false;
    evaluate();
}

void WakeMonitor::evaluate()
{
    bool awake = m_source == Source::WakeState ? m_wakeState == Awake : (!m_sleeping && !m_locked && !m_resumed);
    if (m_querying) {
        awake = false;
    }
    if (awake == m_awake) {
        return;
    }
    m_awake = awake;
    qCInfo(CONTACTSTORED) << (awake ? "awake" : "not awake") << (m_source == Source::WakeState ? "(wake state)" : "(logind, screen saver)");
    Q_EMIT awakeChanged(awake);
}

}

#include "moc_wakemonitor.cpp"
