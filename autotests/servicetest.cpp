// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

// Runs on the private bus of dbus-run-session; the bus activates the
// contactstored of this build (idle timeout 2 s).

#include "reader.h"
#include "schema.h"
#include "testutil.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusServiceWatcher>
#include <QDir>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTest>

using namespace ContactStore;

namespace
{
QDBusMessage call(const QString &method, const QVariantList &args)
{
    QDBusMessage m = QDBusMessage::createMethodCall(QLatin1String(ServiceName), QLatin1String(ObjectPath), QLatin1String(Interface), method);
    m.setArguments(args);
    return QDBusConnection::sessionBus().call(m, QDBus::Block, 20000);
}

QVariant u64(qint64 v)
{
    return QVariant::fromValue(qulonglong(v));
}
}

class Signals : public QObject
{
    Q_OBJECT
public Q_SLOTS:
    void onChanged(qulonglong serial)
    {
        Q_EMIT changed(serial);
    }
    void onAddressBooksChanged()
    {
        Q_EMIT addressBooksChanged();
    }
Q_SIGNALS:
    void changed(qulonglong serial);
    void addressBooksChanged();
};

class ServiceTest : public QObject
{
    Q_OBJECT

    Signals m_signals;

    QString m_data;

private Q_SLOTS:
    void initTestCase()
    {
        const QString home = qEnvironmentVariable("TEST_HOME");
        QVERIFY(home.contains(QLatin1String("home-servicetest")));
        QDir(home).removeRecursively();
        m_data = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
        QVERIFY(m_data.startsWith(home));
        QVERIFY(!QDBusConnection::sessionBus().interface()->isServiceRegistered(QLatin1String(ServiceName)));
    }

    void activationImports()
    {
        // vCards of the old backend are taken over when the service starts.
        QDir().mkpath(m_data + QStringLiteral("/kpeoplevcard"));
        QFile f(m_data + QStringLiteral("/kpeoplevcard/old.vcf"));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(TestUtil::card(QStringLiteral("Old Friend"), QStringLiteral("+49 30 999999")));
        f.close();

        // What contactstore-session.service sends.
        QDBusMessage ping = QDBusMessage::createMethodCall(QLatin1String(ServiceName), QLatin1String(ObjectPath),
                                                           QStringLiteral("org.freedesktop.DBus.Peer"), QStringLiteral("Ping"));
        QCOMPARE(QDBusConnection::sessionBus().call(ping, QDBus::Block, 20000).type(), QDBusMessage::ReplyMessage);

        Reader reader;
        QCOMPARE(reader.open(databasePath()), Reader::State::Open);
        QList<ContactRow> rows;
        qint64 serial;
        QVERIFY(reader.loadAll(&rows, &serial));
        QCOMPARE(rows.size(), 1);
        QCOMPARE(rows.at(0).displayName, QStringLiteral("Old Friend"));
        QVERIFY(QFileInfo::exists(m_data + QStringLiteral("/kpeoplevcard-imported/old.vcf")));
    }

    void writes()
    {
        QDBusConnection bus = QDBusConnection::sessionBus();
        QSignalSpy changed(&m_signals, &Signals::changed);
        QVERIFY(bus.connect(QString(), QLatin1String(ObjectPath), QLatin1String(Interface), QStringLiteral("Changed"), &m_signals, SLOT(onChanged(qulonglong))));

        QDBusMessage r = call(QStringLiteral("Create"), {u64(0), TestUtil::card(QStringLiteral("Dora"), QStringLiteral("0171 5555555"))});
        QCOMPARE(r.type(), QDBusMessage::ReplyMessage);
        const qint64 id = r.arguments().at(0).toLongLong();
        QVERIFY(id > 0);
        QTRY_COMPARE(changed.size(), 1);
        const qint64 serial = changed.at(0).at(0).toLongLong();

        Reader reader;
        QCOMPARE(reader.open(databasePath()), Reader::State::Open);
        QCOMPARE(reader.findByPhone(QStringLiteral("+491715555555")), QList<qint64>{id});

        r = call(QStringLiteral("Update"), {u64(id), TestUtil::card(QStringLiteral("Dora B")), u64(serial)});
        QCOMPARE(r.type(), QDBusMessage::ReplyMessage);
        r = call(QStringLiteral("Update"), {u64(id), TestUtil::card(QStringLiteral("Dora C")), u64(serial)});
        QCOMPARE(r.errorName(), QStringLiteral("io.github.masterxq.ContactStore1.Error.Conflict"));
        r = call(QStringLiteral("Create"), {u64(0), QByteArray("nonsense")});
        QCOMPARE(r.errorName(), QStringLiteral("io.github.masterxq.ContactStore1.Error.Invalid"));
        r = call(QStringLiteral("Delete"), {u64(9999)});
        QCOMPARE(r.errorName(), QStringLiteral("io.github.masterxq.ContactStore1.Error.NotFound"));
        r = call(QStringLiteral("Create"), {u64(42), TestUtil::card(QStringLiteral("X"))});
        QCOMPARE(r.errorName(), QStringLiteral("io.github.masterxq.ContactStore1.Error.NotFound"));
        r = call(QStringLiteral("SetHomeRegion"), {QStringLiteral("Germany")});
        QCOMPARE(r.errorName(), QStringLiteral("io.github.masterxq.ContactStore1.Error.Invalid"));
        r = call(QStringLiteral("Delete"), {u64(id)});
        QCOMPARE(r.type(), QDBusMessage::ReplyMessage);
        QTRY_COMPARE(changed.size(), 3);

        QSignalSpy books(&m_signals, &Signals::addressBooksChanged);
        QVERIFY(bus.connect(QString(), QLatin1String(ObjectPath), QLatin1String(Interface), QStringLiteral("AddressBooksChanged"), &m_signals, SLOT(onAddressBooksChanged())));
        QCOMPARE(call(QStringLiteral("SetAddressBookVisible"), {u64(1), false}).type(), QDBusMessage::ReplyMessage);
        QCOMPARE(call(QStringLiteral("SetAddressBookVisible"), {u64(1), true}).type(), QDBusMessage::ReplyMessage);
        QTRY_COMPARE(books.size(), 2);
    }

    void accountsAndSync()
    {
        // Without KOnlineAccounts there is only the local account.
        QDBusMessage r = call(QStringLiteral("GetAccounts"), {});
        QCOMPARE(r.type(), QDBusMessage::ReplyMessage);
        QCOMPARE(r.signature(), QStringLiteral("aa{sv}"));
        QList<QVariantMap> accounts;
        r.arguments().at(0).value<QDBusArgument>() >> accounts;
        QCOMPARE(accounts.size(), 1);
        QCOMPARE(accounts.at(0).value(QStringLiteral("id")).toULongLong(), 1u);
        QCOMPARE(accounts.at(0).value(QStringLiteral("kind")).toString(), QStringLiteral("local"));
        QCOMPARE(accounts.at(0).value(QStringLiteral("state")).toUInt(), 0u);
        QCOMPARE(accounts.at(0).value(QStringLiteral("lastSync")).toLongLong(), 0);
        QVERIFY(accounts.at(0).contains(QStringLiteral("note")));

        r = call(QStringLiteral("GetAddressBooks"), {});
        QCOMPARE(r.signature(), QStringLiteral("aa{sv}"));
        QList<QVariantMap> books;
        r.arguments().at(0).value<QDBusArgument>() >> books;
        QCOMPARE(books.size(), 1);
        QCOMPARE(books.at(0).value(QStringLiteral("account")).toULongLong(), 1u);
        QVERIFY(books.at(0).value(QStringLiteral("isDefault")).toBool());
        QVERIFY(books.at(0).value(QStringLiteral("visible")).toBool());
        QVERIFY(!books.at(0).value(QStringLiteral("readOnly")).toBool());
        QCOMPARE(books.at(0).value(QStringLiteral("contacts")).toUInt(), 1u);

        QCOMPARE(call(QStringLiteral("Sync"), {u64(1)}).errorName(), QStringLiteral("io.github.masterxq.ContactStore1.Error.Invalid"));
        QCOMPARE(call(QStringLiteral("Sync"), {u64(77)}).errorName(), QStringLiteral("io.github.masterxq.ContactStore1.Error.NotFound"));
        QCOMPARE(call(QStringLiteral("Sync"), {u64(0)}).type(), QDBusMessage::ReplyMessage);
        QCOMPARE(call(QStringLiteral("RequestAccount"), {QString()}).errorName(), QStringLiteral("io.github.masterxq.ContactStore1.Error.Unavailable"));
        // Nothing to follow: no marker for the session start.
        QVERIFY(!QFileInfo::exists(m_data + QStringLiteral("/contactstore/sync-accounts")));
    }

    void idleExitAndRestart()
    {
        QDBusServiceWatcher watcher(QLatin1String(ServiceName), QDBusConnection::sessionBus(), QDBusServiceWatcher::WatchForUnregistration);
        QSignalSpy gone(&watcher, &QDBusServiceWatcher::serviceUnregistered);
        QVERIFY(gone.wait(8000));
        // The WAL is checkpointed on exit.
        QCOMPARE(QFileInfo(databasePath() + QStringLiteral("-wal")).size(), 0);
        // The next call starts it again.
        QCOMPARE(call(QStringLiteral("Create"), {u64(0), TestUtil::card(QStringLiteral("Eve"))}).type(), QDBusMessage::ReplyMessage);
        Reader reader;
        QCOMPARE(reader.open(databasePath()), Reader::State::Open);
        QList<ContactRow> rows;
        qint64 serial;
        QVERIFY(reader.loadAll(&rows, &serial));
        QCOMPARE(rows.size(), 2);
    }
};

QTEST_GUILESS_MAIN(ServiceTest)
#include "servicetest.moc"
