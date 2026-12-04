// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

// The built KPeople plugin, loaded the way KPeople loads it, against the
// contactstored of this build on the private bus.

#include "schema.h"
#include "sqlite.h"
#include "testutil.h"

#include <KPeople/PersonData>
#include <KPeople/PersonPluginManager>
#include <KPeople/PersonsModel>
#include <KPeopleBackend/AbstractEditableContact>
#include <KPeopleBackend/AllContactsMonitor>
#include <KPeopleBackend/BasePersonsDataSource>
#include <KPeopleBackend/ContactMonitor>

#include <KPluginFactory>
#include <KPluginMetaData>

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDir>
#include <QImage>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTest>

using namespace ContactStore;
using namespace KPeople;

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

class PluginTest : public QObject
{
    Q_OBJECT

    BasePersonsDataSourceV2 *m_source = nullptr;
    AllContactsMonitorPtr m_monitor;

    AbstractContact::Ptr contactNamed(const QString &name)
    {
        const auto all = m_monitor->contacts();
        for (const auto &c : all) {
            if (c->customProperty(AbstractContact::NameProperty).toString() == name) {
                return c;
            }
        }
        return {};
    }

    QString uriNamed(const QString &name)
    {
        const auto all = m_monitor->contacts();
        for (auto it = all.cbegin(); it != all.cend(); ++it) {
            if (it.value()->customProperty(AbstractContact::NameProperty).toString() == name) {
                return it.key();
            }
        }
        return {};
    }

private Q_SLOTS:
    void initTestCase()
    {
        const QString home = qEnvironmentVariable("TEST_HOME");
        QVERIFY(home.contains(QLatin1String("home-plugintest")));
        QDir(home).removeRecursively();

        const KPluginMetaData data(qEnvironmentVariable("CONTACTSTORE_PLUGIN"));
        QVERIFY(data.isValid());
        auto result = KPluginFactory::instantiatePlugin<BasePersonsDataSource>(data);
        QVERIFY2(result, qPrintable(result.errorText));
        m_source = qobject_cast<BasePersonsDataSourceV2 *>(result.plugin);
        QVERIFY(m_source);
        QCOMPARE(m_source->sourcePluginId(), QStringLiteral("contactstore"));
        // Only this source, not the plugins installed on the system.
        PersonPluginManager::setDataSourcePlugins({{m_source->sourcePluginId(), m_source}});
    }

    void emptyWithoutDatabase()
    {
        m_monitor = m_source->allContactsMonitor();
        QTRY_VERIFY(m_monitor->isInitialFetchComplete());
        QVERIFY(m_monitor->initialFetchSuccess());
        QCOMPARE(m_monitor->contacts().size(), 0);
    }

    void addThroughKPeople()
    {
        QSignalSpy added(m_monitor.data(), &AllContactsMonitor::contactAdded);
        const QByteArray photo = TestUtil::jpeg(640, 480);
        QVERIFY(PersonPluginManager::addContact(
            {{QStringLiteral("vcard"), TestUtil::withPhoto3(TestUtil::card(QStringLiteral("Fiona"), QStringLiteral("030 1234567"), QStringLiteral("fi@example.org")), photo)}}));
        // Applied before addContact returns.
        QCOMPARE(added.size(), 1);
        const AbstractContact::Ptr c = contactNamed(QStringLiteral("Fiona"));
        QVERIFY(c);
        QCOMPARE(c->customProperty(AbstractContact::PhoneNumberProperty).toString(), QStringLiteral("030 1234567"));
        QCOMPARE(c->customProperty(AbstractContact::AllPhoneNumbersProperty).toList().size(), 1);
        QCOMPARE(c->customProperty(AbstractContact::AllEmailsProperty).toStringList(), QStringList{QStringLiteral("fi@example.org")});
        const QImage picture = c->customProperty(AbstractContact::PictureProperty).value<QImage>();
        QCOMPARE(picture.width(), 256);
        const QByteArray vcard = c->customProperty(AbstractContact::VCardProperty).toByteArray();
        QVERIFY(vcard.contains("PHOTO;ENCODING=b;TYPE=JPEG:"));
        QCOMPARE(c->customProperty(QStringLiteral("addressBook")).toString(), QStringLiteral("contactstore:/addressbooks/1"));
        QCOMPARE(c->customProperty(QStringLiteral("accountKind")).toString(), QStringLiteral("local"));
    }

    void personsModel()
    {
        PersonsModel model;
        QSignalSpy ready(&model, &PersonsModel::modelInitialized);
        QVERIFY(ready.wait(5000));
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.index(0, 0).data(PersonsModel::FormattedNameRole).toString(), QStringLiteral("Fiona"));
        QVERIFY(!model.index(0, 0).data(PersonsModel::PhotoRole).isNull());
    }

    // The first model of a process: the monitor reads the contacts in the
    // background, after the model has taken the (still empty) list.
    void personsModelWhileLoading()
    {
        m_monitor.reset();
        PersonsModel model;
        // Keeps the monitor of this model for the following tests.
        const auto restore = qScopeGuard([this] {
            m_monitor = m_source->allContactsMonitor();
        });
        QSignalSpy ready(&model, &PersonsModel::modelInitialized);
        QVERIFY(ready.wait(5000));
        QCOMPARE(ready.at(0).at(0).toBool(), true);
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.index(0, 0).data(PersonsModel::FormattedNameRole).toString(), QStringLiteral("Fiona"));
    }

    void changesFromOtherProcesses()
    {
        QSignalSpy added(m_monitor.data(), &AllContactsMonitor::contactAdded);
        QSignalSpy changed(m_monitor.data(), &AllContactsMonitor::contactChanged);
        QSignalSpy removed(m_monitor.data(), &AllContactsMonitor::contactRemoved);
        QDBusMessage r = call(QStringLiteral("Create"), {u64(0), TestUtil::card(QStringLiteral("Gerd"))});
        QCOMPARE(r.type(), QDBusMessage::ReplyMessage);
        const qint64 id = r.arguments().at(0).toLongLong();
        QTRY_COMPARE(added.size(), 1);
        QCOMPARE(added.at(0).at(0).toString(), QStringLiteral("contactstore:/%1").arg(id));
        QCOMPARE(call(QStringLiteral("Update"), {u64(id), TestUtil::card(QStringLiteral("Gerd 2")), u64(0)}).type(), QDBusMessage::ReplyMessage);
        QTRY_COMPARE(changed.size(), 1);
        QVERIFY(contactNamed(QStringLiteral("Gerd 2")));
        QCOMPARE(call(QStringLiteral("Delete"), {u64(id)}).type(), QDBusMessage::ReplyMessage);
        QTRY_COMPARE(removed.size(), 1);

        // A hidden address book takes its contacts out of every model.
        QCOMPARE(call(QStringLiteral("SetAddressBookVisible"), {u64(1), false}).type(), QDBusMessage::ReplyMessage);
        QTRY_COMPARE(m_monitor->contacts().size(), 0);
        QCOMPARE(call(QStringLiteral("SetAddressBookVisible"), {u64(1), true}).type(), QDBusMessage::ReplyMessage);
        QTRY_COMPARE(m_monitor->contacts().size(), 1);
    }

    void edit()
    {
        auto c = AbstractEditableContact::Ptr(static_cast<AbstractEditableContact *>(contactNamed(QStringLiteral("Fiona")).data()));
        QVERIFY(c);
        QByteArray vcard = c->customProperty(AbstractContact::VCardProperty).toByteArray();
        vcard.replace("FN:Fiona", "FN:Fiona K");
        QVERIFY(c->setCustomProperty(AbstractContact::VCardProperty, vcard));
        QCOMPARE(c->customProperty(AbstractContact::NameProperty).toString(), QStringLiteral("Fiona K"));
        // The photo came back within the vCard and is still there.
        QCOMPARE(c->customProperty(AbstractContact::PictureProperty).value<QImage>().width(), 256);

        // Changed elsewhere since this process read it: refused.
        const qint64 id = uriNamed(QStringLiteral("Fiona K")).mid(QStringLiteral("contactstore:/").size()).toLongLong();
        QCOMPARE(call(QStringLiteral("Update"), {u64(id), TestUtil::card(QStringLiteral("Fiona X")), u64(0)}).type(), QDBusMessage::ReplyMessage);
        QVERIFY(!c->setCustomProperty(AbstractContact::VCardProperty, TestUtil::card(QStringLiteral("Fiona Y"))));
        QTRY_COMPARE(c->customProperty(AbstractContact::NameProperty).toString(), QStringLiteral("Fiona X"));
    }

    void singleContact()
    {
        QDBusMessage r = call(QStringLiteral("Create"), {u64(0), TestUtil::card(QStringLiteral("Ida"), QStringLiteral("0170 5555555"))});
        QCOMPARE(r.type(), QDBusMessage::ReplyMessage);
        const qint64 id = r.arguments().at(0).toLongLong();
        const QString uri = QStringLiteral("contactstore:/%1").arg(id);

        // Read on its own, not filtered from the list of all contacts.
        const ContactMonitorPtr watch = m_source->contactMonitor(uri);
        QCOMPARE(watch->metaObject()->className(), "ContactStore::ContactWatch");
        QVERIFY(watch->contact());
        QCOMPARE(watch->contact()->customProperty(AbstractContact::NameProperty).toString(), QStringLiteral("Ida"));
        {
            const PersonData person(uri);
            QCOMPARE(person.name(), QStringLiteral("Ida"));
            QCOMPARE(person.contactCustomProperty(AbstractContact::PhoneNumberProperty).toString(), QStringLiteral("0170 5555555"));
        }

        // A person shown while the contact changes follows the change: KPeople
        // keeps the contact object of a person and expects it to change.
        const PersonData shown(uri);
        QSignalSpy changed(watch.data(), &ContactMonitor::contactChanged);
        QCOMPARE(call(QStringLiteral("Update"), {u64(id), TestUtil::card(QStringLiteral("Ida B")), u64(0)}).type(), QDBusMessage::ReplyMessage);
        QTRY_COMPARE(changed.size(), 1);
        QCOMPARE(watch->contact()->customProperty(AbstractContact::NameProperty).toString(), QStringLiteral("Ida B"));
        QCOMPARE(shown.name(), QStringLiteral("Ida B"));

        // Hidden with its address book, back when it is shown again.
        QCOMPARE(call(QStringLiteral("SetAddressBookVisible"), {u64(1), false}).type(), QDBusMessage::ReplyMessage);
        QTRY_VERIFY(!watch->contact());
        QCOMPARE(call(QStringLiteral("SetAddressBookVisible"), {u64(1), true}).type(), QDBusMessage::ReplyMessage);
        QTRY_VERIFY(watch->contact());

        QCOMPARE(call(QStringLiteral("Delete"), {u64(id)}).type(), QDBusMessage::ReplyMessage);
        QTRY_VERIFY(!watch->contact());
        QVERIFY(!m_source->contactMonitor(QStringLiteral("contactstore:/987654"))->contact());
    }

#ifdef CONTACTSTORE_KPEOPLE_V3
    void addressBooksAndLookup()
    {
        auto *v3 = qobject_cast<BasePersonsDataSourceV3 *>(m_source);
        QVERIFY(v3);
        const QList<AddressBook> books = PersonPluginManager::addressBooks();
        QCOMPARE(books.size(), 1);
        QCOMPARE(books.at(0).id(), QStringLiteral("contactstore:/addressbooks/1"));
        QCOMPARE(books.at(0).sourceId(), QStringLiteral("contactstore"));
        QCOMPARE(books.at(0).accountName(), QStringLiteral("On the phone"));
        QVERIFY(!books.at(0).isReadOnly());
        QCOMPARE(PersonPluginManager::defaultAddressBook(), QStringLiteral("contactstore:/addressbooks/1"));

        QSignalSpy contactsChanged(v3, &BasePersonsDataSourceV3::contactsChanged);
        const QString uri = PersonPluginManager::createContact({{QStringLiteral("vcard"), TestUtil::card(QStringLiteral("Hanna"), QStringLiteral("+49 171 7777777"), QStringLiteral("Hanna@Example.org"))},
                                                                {QStringLiteral("addressBook"), QStringLiteral("contactstore:/addressbooks/1")}});
        QVERIFY(uri.startsWith(QLatin1String("contactstore:/")));
        QVERIFY(!contactsChanged.isEmpty());
        QCOMPARE(contactsChanged.last().at(0).toStringList(), QStringList{uri});
        QVERIFY(!PersonPluginManager::createContact({{QStringLiteral("vcard"), TestUtil::card(QStringLiteral("Nowhere"))},
                                                     {QStringLiteral("addressBook"), QStringLiteral("contactstore:/addressbooks/99")}})
                     .size());

        QCOMPARE(PersonPluginManager::findContacts(AbstractContact::PhoneNumberProperty, QStringLiteral("0171 7777777")), QStringList{uri});
        QCOMPARE(PersonPluginManager::findContacts(AbstractContact::PhoneNumberProperty, QStringLiteral("7777777")), QStringList{uri});
        QCOMPARE(PersonPluginManager::findContacts(AbstractContact::PhoneNumberProperty, QStringLiteral("+43 171 7777777")), QStringList());
        QCOMPARE(PersonPluginManager::findContacts(AbstractContact::EmailProperty, QStringLiteral("hanna@example.org")), QStringList{uri});

        // Changes by other processes reach lookup users without a monitor.
        contactsChanged.clear();
        const qint64 id = uri.mid(QStringLiteral("contactstore:/").size()).toLongLong();
        QCOMPARE(call(QStringLiteral("Delete"), {u64(id)}).type(), QDBusMessage::ReplyMessage);
        QTRY_VERIFY(!contactsChanged.isEmpty());
        QCOMPARE(contactsChanged.last().at(0).toStringList(), QStringList{uri});

        QSignalSpy booksChanged(v3, &BasePersonsDataSourceV3::addressBooksChanged);
        QCOMPARE(call(QStringLiteral("SetDefaultAddressBook"), {u64(1)}).type(), QDBusMessage::ReplyMessage);
        QTRY_COMPARE(booksChanged.size(), 1);
    }
#else
    void lookup()
    {
        QVERIFY(m_source->addContact({{QStringLiteral("vcard"), TestUtil::card(QStringLiteral("Hanna"), QStringLiteral("+49 171 7777777"))}}));
        QVERIFY(!uriNamed(QStringLiteral("Hanna")).isEmpty());
    }
#endif

    void deleteThroughKPeople()
    {
        const QString uri = uriNamed(QStringLiteral("Fiona X"));
        QVERIFY(!uri.isEmpty());
        QVERIFY(m_source->deleteContact(uri));
        QVERIFY(!m_monitor->contacts().value(uri));
        QVERIFY(!m_source->deleteContact(QStringLiteral("contactstore:/987654")));
        QVERIFY(!m_source->deleteContact(QStringLiteral("vcard:/x")));
    }

    void lastError()
    {
        QString error;
        // Changed elsewhere since this process read it.
        QVERIFY(m_source->addContact({{QStringLiteral("vcard"), TestUtil::card(QStringLiteral("Ida"))}}));
        auto c = AbstractEditableContact::Ptr(static_cast<AbstractEditableContact *>(contactNamed(QStringLiteral("Ida")).data()));
        QVERIFY(c);
        const qint64 id = uriNamed(QStringLiteral("Ida")).mid(QStringLiteral("contactstore:/").size()).toLongLong();
        QCOMPARE(call(QStringLiteral("Update"), {u64(id), TestUtil::card(QStringLiteral("Ida X")), u64(0)}).type(), QDBusMessage::ReplyMessage);
        QVERIFY(!c->setCustomProperty(AbstractContact::VCardProperty, TestUtil::card(QStringLiteral("Ida Y"))));
        QVERIFY(QMetaObject::invokeMethod(m_source, "lastError", Qt::DirectConnection, qReturnArg(error)));
        QCOMPARE(error, QStringLiteral("Conflict"));

        // A read-only address book, as a synchronisation adds it.
        {
            Database db;
            QVERIFY(db.open(databasePath(), Database::Mode::Write));
            QVERIFY(db.exec("INSERT INTO addressbooks (id, account_id, remote_url, display_name, read_only, visible) VALUES (90, 1, 'https://x/', 'Shared', 1, 0)"));
        }
        QVERIFY(!m_source->addContact({{QStringLiteral("vcard"), TestUtil::card(QStringLiteral("Jan"))}, {QStringLiteral("addressBook"), QStringLiteral("contactstore:/addressbooks/90")}}));
        QVERIFY(QMetaObject::invokeMethod(m_source, "lastError", Qt::DirectConnection, qReturnArg(error)));
        QCOMPARE(error, QStringLiteral("ReadOnly"));
        QVERIFY(!m_source->addContact({{QStringLiteral("vcard"), TestUtil::card(QStringLiteral("Jan"))}, {QStringLiteral("addressBook"), QStringLiteral("elsewhere")}}));
        QVERIFY(QMetaObject::invokeMethod(m_source, "lastError", Qt::DirectConnection, qReturnArg(error)));
        QCOMPARE(error, QStringLiteral("NotFound"));

        // Cleared by the next change that succeeds.
        QTRY_VERIFY(!uriNamed(QStringLiteral("Ida X")).isEmpty());
        QVERIFY(m_source->deleteContact(uriNamed(QStringLiteral("Ida X"))));
        QVERIFY(QMetaObject::invokeMethod(m_source, "lastError", Qt::DirectConnection, qReturnArg(error)));
        QVERIFY(error.isEmpty());
    }

    void cleanupTestCase()
    {
        m_monitor.reset();
    }
};

QTEST_MAIN(PluginTest)
#include "plugintest.moc"
