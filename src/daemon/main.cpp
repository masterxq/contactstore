// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "migration.h"
#include "onlineaccounts.h"
#include "schema.h"
#include "service.h"
#include "store.h"
#include "sync.h"
#include "wakemonitor.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDateTime>
#include <QStandardPaths>

#include <cstdio>

using namespace ContactStore;

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("contactstored"));
    app.setApplicationVersion(QStringLiteral(CONTACTSTORE_VERSION));
    // Every KJob holds an event loop locker: when the last job of a
    // synchronisation run is gone, the application would quit. The service
    // decides itself when to end (Service::idle).
    app.setQuitLockEnabled(false);

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Contact store service"));
    parser.addHelpOption();
    parser.addVersionOption();
    QCommandLineOption idleOption(QStringLiteral("idle-timeout"),
                                  QStringLiteral("Seconds without calls before the service exits (0: never)."),
                                  QStringLiteral("seconds"),
                                  QString::number(Service::DefaultIdleTimeout));
    parser.addOption(idleOption);
    parser.process(app);

    if (!QDBusConnection::sessionBus().isConnected()) {
        std::fprintf(stderr, "contactstored: no session bus\n");
        return 1;
    }

    Store store;
    QString error;
    if (!store.open(databasePath(), &error)) {
        std::fprintf(stderr, "contactstored: cannot open %s: %s\n", qPrintable(databasePath()), qPrintable(error));
        return 1;
    }

    // Before the name is taken, so the first call sees the imported contacts.
    Migration migration(store,
                        QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation),
                        QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation));
    QString message;
    int imported = 0;
    const Migration::Outcome outcome = migration.run(
        [](const QString &oldUri, const QString &newUri, const QString &personUri) {
            QDBusMessage removed =
                QDBusMessage::createSignal(QStringLiteral("/KPeople"), QStringLiteral("org.kde.KPeople"), QStringLiteral("ContactRemovedFromPerson"));
            removed.setArguments({oldUri});
            QDBusConnection::sessionBus().send(removed);
            QDBusMessage added =
                QDBusMessage::createSignal(QStringLiteral("/KPeople"), QStringLiteral("org.kde.KPeople"), QStringLiteral("ContactAddedToPerson"));
            added.setArguments({newUri, personUri});
            QDBusConnection::sessionBus().send(added);
        },
        &message,
        &imported);
    if (outcome == Migration::Outcome::Retry) {
        std::fprintf(stderr, "contactstored: kpeoplevcard import postponed: %s\n", qPrintable(message));
    } else if (outcome == Migration::Outcome::Done && imported > 0) {
        std::fprintf(stderr, "contactstored: imported %d contacts from kpeoplevcard\n", imported);
    }

    store.purgeTombstones(QDateTime::currentSecsSinceEpoch());

    const int idle = parser.value(idleOption).toInt();
    Service service(store, idle > 0 ? idle : 0);
    if (!service.start(imported > 0)) {
        return 1;
    }
    WakeMonitor wake(QDBusConnection::sessionBus(), QDBusConnection::systemBus());
    OnlineAccounts accounts(store, QDBusConnection::sessionBus());
    SyncEngine sync(store, accounts, wake);
    service.setSync(&sync, &accounts);
    return app.exec();
}
