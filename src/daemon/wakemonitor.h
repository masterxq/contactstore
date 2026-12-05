// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <QDBusConnection>
#include <QObject>

class QDBusPendingCallWatcher;
class QDBusServiceWatcher;

namespace ContactStore
{

/*
 * Tells whether the user is at the device: the only time the service may use
 * the network. With TUXLING it follows the wake state of PowerDevil
 * (org.kde.Solid.PowerManagement.WakeState: Awake, Dark, Suspending) while
 * PowerDevil offers it. Otherwise: awake unless logind prepares for sleep or
 * the screen is locked (org.freedesktop.ScreenSaver); after a resume only
 * once the screen saver reports it is not active.
 */
class WakeMonitor : public QObject
{
    Q_OBJECT

public:
    enum class Source {
        WakeState,
        Fallback,
    };

    WakeMonitor(const QDBusConnection &session, const QDBusConnection &system, QObject *parent = nullptr);

    bool isAwake() const
    {
        return m_awake;
    }
    Source source() const
    {
        return m_source;
    }

Q_SIGNALS:
    void awakeChanged(bool awake);

private Q_SLOTS:
    void onWakeStateChanged(uint state, const QString &reason, qulonglong sequence);
    void onPrepareForSleep(bool start);
    void onScreenSaverActiveChanged(bool active);

private:
    void queryWakeState();
    void queryScreenSaver();
    void evaluate();

    QDBusConnection m_session;
    QDBusConnection m_system;
    QDBusServiceWatcher *m_powerDevil = nullptr;
    Source m_source = Source::Fallback;
    uint m_wakeState = 0;
    bool m_sleeping = false;
    bool m_locked = false;
    bool m_resumed = true; // at the start and after a resume until the screen saver answered
    bool m_querying = false; // first answer about the wake state outstanding
    bool m_awake = false;
};

}
