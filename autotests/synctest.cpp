// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

// Two-way synchronisation against a local Radicale CardDAV server, with
// KOnlineAccounts, PowerDevil, the screen saver and logind played by objects
// of this test on the private test bus.

#include "onlineaccounts.h"
#include "schema.h"
#include "store.h"
#include "sync.h"
#include "testutil.h"
#include "wakemonitor.h"

#include <QDBusAbstractAdaptor>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusContext>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusUnixFileDescriptor>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QProcess>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTest>
#include <QUrl>

#include <optional>

#include <unistd.h>

using namespace ContactStore;

namespace
{
const QString UserName = QStringLiteral("test");
const QString Password = QStringLiteral("secret");
const QString KoaId = QStringLiteral("a1");
}

// org.kde.KOnlineAccounts as far as the service uses it.
class FakeAccount : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.kde.KOnlineAccounts.Account")
    Q_PROPERTY(QString displayName READ displayName)
    Q_PROPERTY(QStringList types READ types)
    Q_PROPERTY(QString icon READ icon)

public:
    QString displayName() const
    {
        return QStringLiteral("Nextcloud");
    }
    QStringList types() const
    {
        return typeList;
    }
    QString icon() const
    {
        return QStringLiteral("nextcloud");
    }
    bool callerAllowed() const;

    QHash<QString, QString> *apps = nullptr; // unique name -> app id
    bool granted = true;
    QStringList typeList{QStringLiteral("nextcloud"), QStringLiteral("caldav"), QStringLiteral("carddav")};
    QString url;
    QString password = Password;
};

class FakeCardDav : public QDBusAbstractAdaptor
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.kde.KOnlineAccounts.CardDAV")
    Q_PROPERTY(QString url READ url)
    Q_PROPERTY(QString username READ username)

public:
    explicit FakeCardDav(FakeAccount *account)
        : QDBusAbstractAdaptor(account)
        , m_account(account)
    {
    }
    QString url() const
    {
        return m_account->callerAllowed() ? m_account->url : QString();
    }
    QString username() const
    {
        return m_account->callerAllowed() ? UserName : QString();
    }

public Q_SLOTS:
    QDBusUnixFileDescriptor password()
    {
        if (!m_account->callerAllowed()) {
            return {};
        }
        int fds[2];
        if (pipe(fds) != 0) {
            return {};
        }
        const QByteArray data = m_account->password.toUtf8();
        if (write(fds[1], data.constData(), data.size()) != data.size()) {
            qWarning("short write");
        }
        close(fds[1]);
        QDBusUnixFileDescriptor fd(fds[0]);
        close(fds[0]);
        return fd;
    }

private:
    FakeAccount *m_account;
};

bool FakeAccount::callerAllowed() const
{
    if (!calledFromDBus()) {
        return false;
    }
    if (!granted || apps->value(message().service()) != QLatin1String(OnlineAccounts::AppId)) {
        sendErrorReply(QDBusError::AccessDenied, QStringLiteral("Caller is not authorized"));
        return false;
    }
    return true;
}

class FakeManager : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.kde.KOnlineAccounts.Manager")
    Q_PROPERTY(QList<QDBusObjectPath> accounts READ accounts)

public:
    QList<QDBusObjectPath> accounts() const
    {
        QList<QDBusObjectPath> out;
        if (account && account->granted && apps.contains(message().service())) {
            out.append(QDBusObjectPath(QStringLiteral("/org/kde/KOnlineAccounts/Accounts/") + KoaId));
        }
        return out;
    }

    QHash<QString, QString> apps;
    FakeAccount *account = nullptr;
    QStringList requested;

public Q_SLOTS:
    Q_SCRIPTABLE void registerApp(const QString &appId)
    {
        apps.insert(message().service(), appId);
    }
    Q_SCRIPTABLE void requestAccount(const QStringList &types, const QString &windowHandle)
    {
        requested.append(types.join(QLatin1Char(',')) + QLatin1Char('|') + windowHandle);
    }

Q_SIGNALS:
    Q_SCRIPTABLE void accountRemoved(const QDBusObjectPath &account);
    Q_SCRIPTABLE void accountAccessGranted(const QDBusObjectPath &account, const QString &xdgActivationToken);
    Q_SCRIPTABLE void accountChanged(const QDBusObjectPath &account);
};

// PowerDevil with the wake state.
class FakeWakeState : public QObject
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.kde.Solid.PowerManagement.WakeState")
    Q_PROPERTY(uint State READ state)

public:
    uint state() const
    {
        return m_state;
    }
    void set(uint state)
    {
        m_state = state;
        Q_EMIT StateChanged(state, QStringLiteral("test"), ++m_sequence);
    }

Q_SIGNALS:
    Q_SCRIPTABLE void StateChanged(uint state, const QString &reason, qulonglong sequence);

private:
    uint m_state = 1;
    qulonglong m_sequence = 0;
};

class FakeScreenSaver : public QObject
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.ScreenSaver")

public:
    bool active = false;
    void set(bool a)
    {
        active = a;
        Q_EMIT ActiveChanged(a);
    }

public Q_SLOTS:
    Q_SCRIPTABLE bool GetActive()
    {
        return active;
    }

Q_SIGNALS:
    Q_SCRIPTABLE void ActiveChanged(bool active);
};

class FakeLogind : public QObject
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.login1.Manager")

public:
    void sleep(bool start)
    {
        Q_EMIT PrepareForSleep(start);
    }

Q_SIGNALS:
    Q_SCRIPTABLE void PrepareForSleep(bool start);
};

// Passes HTTP between KDAV and Radicale and plays servers that refuse
// sync-collection on some address books (as Nextcloud does for the ones it
// generates) or fail on them. One upstream connection per client connection;
// QNetworkAccessManager sends the next request only after the last answer.
class CardDavProxy : public QObject
{
    Q_OBJECT

public:
    enum class Rule {
        RefuseSync, // REPORT sync-collection: 403 supported-report
        Fail, // everything: 500
    };

    bool listen(int upstreamPort)
    {
        m_upstreamPort = upstreamPort;
        connect(&m_server, &QTcpServer::newConnection, this, &CardDavProxy::accept);
        return m_server.listen(QHostAddress::LocalHost, 0);
    }
    int port() const
    {
        return m_server.serverPort();
    }
    // Rules by path prefix of the address book.
    QHash<QString, Rule> rules;

private:
    void accept()
    {
        while (QTcpSocket *client = m_server.nextPendingConnection()) {
            auto *upstream = new QTcpSocket(client);
            auto *buffer = new QByteArray;
            connect(client, &QObject::destroyed, this, [buffer] {
                delete buffer;
            });
            upstream->connectToHost(QHostAddress::LocalHost, quint16(m_upstreamPort));
            connect(upstream, &QTcpSocket::readyRead, client, [client, upstream] {
                client->write(upstream->readAll());
            });
            connect(upstream, &QTcpSocket::disconnected, client, &QTcpSocket::disconnectFromHost);
            connect(client, &QTcpSocket::disconnected, client, &QObject::deleteLater);
            connect(client, &QTcpSocket::readyRead, this, [this, client, upstream, buffer] {
                buffer->append(client->readAll());
                forward(client, upstream, buffer);
            });
        }
    }

    void forward(QTcpSocket *client, QTcpSocket *upstream, QByteArray *buffer)
    {
        for (;;) {
            const qsizetype end = buffer->indexOf("\r\n\r\n");
            if (end < 0) {
                return;
            }
            const QByteArray head = buffer->left(end + 4);
            qsizetype length = 0;
            const QList<QByteArray> lines = head.split('\n');
            for (const QByteArray &line : lines) {
                if (line.toLower().startsWith("content-length:")) {
                    length = line.mid(15).trimmed().toLongLong();
                }
            }
            if (buffer->size() < head.size() + length) {
                return;
            }
            const QByteArray request = buffer->left(head.size() + length);
            buffer->remove(0, request.size());
            const QList<QByteArray> first = lines.value(0).trimmed().split(' ');
            const QString path = QUrl::fromPercentEncoding(first.value(1));
            const QByteArray verb = first.value(0);
            std::optional<Rule> rule;
            for (auto it = rules.cbegin(); it != rules.cend(); ++it) {
                if (path.startsWith(it.key())) {
                    rule = it.value();
                }
            }
            if (rule == Rule::Fail) {
                client->write("HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\n\r\n");
            } else if (rule == Rule::RefuseSync && verb == "REPORT" && request.contains("sync-collection")) {
                const QByteArray body = R"(<?xml version="1.0" encoding="utf-8"?><d:error xmlns:d="DAV:"><d:supported-report/></d:error>)";
                client->write("HTTP/1.1 403 Forbidden\r\nContent-Type: application/xml; charset=utf-8\r\nContent-Length: "
                              + QByteArray::number(body.size()) + "\r\n\r\n" + body);
            } else {
                upstream->write(request);
            }
        }
    }

    QTcpServer m_server;
    int m_upstreamPort = 0;
};

class SyncTest : public QObject
{
    Q_OBJECT

    QString m_home;
    QProcess m_radicale;
    int m_port = 0;
    CardDavProxy m_proxy;
    QNetworkAccessManager m_nam;

    QDBusConnection m_koaBus{QString()};
    QDBusConnection m_otherBus{QString()};
    FakeManager m_manager;
    FakeAccount *m_account = nullptr;
    FakeScreenSaver m_screenSaver;
    FakeLogind m_logind;
    FakeWakeState m_wakeState;

    Store m_store;
    std::unique_ptr<WakeMonitor> m_wake;
    std::unique_ptr<OnlineAccounts> m_accounts;
    std::unique_ptr<SyncEngine> m_engine;
    qint64 m_accountId = 0;
    qint64 m_book = 0;

    // Server side, as another client would see it.

    // path: below the home of the user, e.g. contacts/anna.vcf
    QUrl serverUrl(const QString &path) const
    {
        QUrl url(QStringLiteral("http://127.0.0.1:%1/%2/%3").arg(m_port).arg(UserName, path));
        url.setUserName(UserName);
        url.setPassword(Password);
        return url;
    }

    int request(const QByteArray &verb, const QString &name, const QByteArray &body = QByteArray(), QByteArray *out = nullptr)
    {
        return requestPath(verb, QStringLiteral("contacts/") + name, body, out);
    }

    int requestPath(const QByteArray &verb, const QString &path, const QByteArray &body = QByteArray(), QByteArray *out = nullptr)
    {
        QNetworkRequest req(serverUrl(path));
        req.setRawHeader("Authorization", "Basic " + (UserName + QLatin1Char(':') + Password).toUtf8().toBase64());
        if (!body.isEmpty()) {
            req.setHeader(QNetworkRequest::ContentTypeHeader, verb == "PUT" ? QByteArray("text/vcard") : QByteArray("text/xml"));
        }
        if (verb == "PROPFIND") {
            req.setRawHeader("Depth", "1");
        }
        QNetworkReply *reply = m_nam.sendCustomRequest(req, verb, body);
        QEventLoop loop;
        connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
        loop.exec();
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (out) {
            *out = reply->readAll();
        }
        reply->deleteLater();
        return code;
    }

    bool put(const QString &name, const QByteArray &vcard)
    {
        return putPath(QStringLiteral("contacts/") + name, vcard);
    }

    bool putPath(const QString &path, const QByteArray &vcard)
    {
        const int code = requestPath("PUT", path, vcard);
        return code == 201 || code == 204;
    }

    // A new address book next to contacts/.
    bool makeAddressBook(const QString &name, const QString &displayName)
    {
        const QByteArray body = R"(<?xml version="1.0" encoding="utf-8"?>)"
                                R"(<d:mkcol xmlns:d="DAV:" xmlns:card="urn:ietf:params:xml:ns:carddav"><d:set><d:prop>)"
                                R"(<d:resourcetype><d:collection/><card:addressbook/></d:resourcetype><d:displayname>)"
            + displayName.toUtf8() + "</d:displayname></d:prop></d:set></d:mkcol>";
        return requestPath("MKCOL", name + QLatin1Char('/'), body) == 201;
    }

    qint64 bookByPath(const QString &name)
    {
        const QList<Store::AddressBook> books = m_store.addressBooks(m_accountId);
        for (const Store::AddressBook &b : books) {
            if (b.remoteUrl.endsWith(QLatin1Char('/') + name + QLatin1Char('/'))) {
                return b.id;
            }
        }
        return 0;
    }

    QStringList namesIn(qint64 book)
    {
        QStringList names;
        Statement q(m_store.database(), "SELECT display_name FROM contacts WHERE addressbook_id = ? AND deleted = 0 ORDER BY display_name");
        q.bind(1, book);
        while (q.step() == Statement::Row) {
            names.append(q.text(0));
        }
        return names;
    }

    QByteArray serverGet(const QString &name)
    {
        QByteArray data;
        return request("GET", name, QByteArray(), &data) == 200 ? data : QByteArray();
    }

    // Names of the resources in the address book.
    QStringList serverNames()
    {
        QByteArray data;
        request("PROPFIND", QString(), "<?xml version=\"1.0\"?><propfind xmlns=\"DAV:\"><prop><getetag/></prop></propfind>", &data);
        QStringList names;
        const QString text = QString::fromUtf8(data);
        static const QRegularExpression href(QStringLiteral("<[A-Za-z0-9]*:?href>[^<]*/contacts/([^<]+)</"));
        auto it = href.globalMatch(text);
        while (it.hasNext()) {
            names.append(QUrl::fromPercentEncoding(it.next().captured(1).toUtf8()));
        }
        names.sort();
        return names;
    }

    QString serverNameFor(const QString &uidPart)
    {
        const QStringList names = serverNames();
        for (const QString &n : names) {
            if (serverGet(n).contains(uidPart.toUtf8())) {
                return n;
            }
        }
        return QString();
    }

    // Local side.

    struct Local {
        qint64 id = 0;
        QString name;
        QString vcard;
        QString href;
        bool dirty = false;
    };

    QList<Local> localContacts()
    {
        QList<Local> out;
        Statement q(m_store.database(),
                    "SELECT id, display_name, vcard, href, dirty FROM contacts WHERE addressbook_id = ? AND deleted = 0 ORDER BY display_name");
        q.bind(1, m_book);
        while (q.step() == Statement::Row) {
            out.append({q.int64(0), q.text(1), q.text(2), q.text(3), q.int64(4) != 0});
        }
        return out;
    }

    QStringList localNames()
    {
        QStringList names;
        const QList<Local> all = localContacts();
        for (const Local &l : all) {
            names.append(l.name);
        }
        return names;
    }

    Local local(const QString &name)
    {
        const QList<Local> all = localContacts();
        for (const Local &l : all) {
            if (l.name == name) {
                return l;
            }
        }
        return {};
    }

    // Runs a synchronisation and returns its final state.
    uint sync(int timeout = 20000)
    {
        QList<uint> states;
        auto c = connect(m_engine.get(), &SyncEngine::stateChanged, this, [&](qint64 account, uint state) {
            if (account == m_accountId) {
                states.append(state);
            }
        });
        m_engine->requestSync(m_accountId);
        const bool done = QTest::qWaitFor(
            [&] {
                return !states.isEmpty() && states.last() != SyncEngine::Running && states.last() != SyncEngine::Waiting;
            },
            timeout);
        disconnect(c);
        return done ? states.last() : 999;
    }

    QByteArray card(const QString &uid, const QString &name, const QList<QByteArray> &extra = {})
    {
        QByteArray v = "BEGIN:VCARD\r\nVERSION:3.0\r\nUID:" + uid.toUtf8() + "\r\nFN:" + name.toUtf8() + "\r\nN:" + name.toUtf8() + ";;;;\r\n";
        for (const QByteArray &l : extra) {
            v += l + "\r\n";
        }
        return v + "END:VCARD\r\n";
    }

private Q_SLOTS:
    void initTestCase()
    {
        m_home = qEnvironmentVariable("TEST_HOME");
        QVERIFY(m_home.contains(QLatin1String("home-synctest")));
        QDir(m_home).removeRecursively();
        QVERIFY(QDir().mkpath(m_home));

        const QString radicale = QStandardPaths::findExecutable(QStringLiteral("radicale"));
        if (radicale.isEmpty()) {
            QSKIP("radicale not installed");
        }
        {
            QTcpServer probe;
            QVERIFY(probe.listen(QHostAddress::LocalHost, 0));
            m_port = probe.serverPort();
        }
        const QString dir = m_home + QStringLiteral("/radicale");
        QVERIFY(QDir().mkpath(dir + QStringLiteral("/collections/collection-root/test/contacts")));
        QFile props(dir + QStringLiteral("/collections/collection-root/test/contacts/.Radicale.props"));
        QVERIFY(props.open(QIODevice::WriteOnly));
        props.write(R"({"tag": "VADDRESSBOOK", "D:displayname": "Contacts"})");
        props.close();
        QFile users(dir + QStringLiteral("/users"));
        QVERIFY(users.open(QIODevice::WriteOnly));
        users.write((UserName + QLatin1Char(':') + Password + QLatin1Char('\n')).toUtf8());
        users.close();
        // As owner_only, except for the address book "system", which the
        // user may only read (as servers generate it, such as Nextcloud's
        // address book of the users of the instance).
        QFile rights(dir + QStringLiteral("/rights"));
        QVERIFY(rights.open(QIODevice::WriteOnly));
        rights.write("[root]\nuser: .+\ncollection:\npermissions: R\n"
                     "[principal]\nuser: .+\ncollection: {user}\npermissions: RW\n"
                     "[system]\nuser: .+\ncollection: {user}/system\npermissions: r\n"
                     "[own]\nuser: .+\ncollection: {user}/[^/]+\npermissions: rw\n");
        rights.close();
        QFile config(dir + QStringLiteral("/config"));
        QVERIFY(config.open(QIODevice::WriteOnly));
        config.write(QStringLiteral("[server]\nhosts = 127.0.0.1:%1\n[auth]\ntype = htpasswd\nhtpasswd_filename = %2/users\n"
                                    "htpasswd_encryption = plain\n[storage]\nfilesystem_folder = %2/collections\n"
                                    "[rights]\ntype = from_file\nfile = %2/rights\n[logging]\nlevel = warning\n")
                         .arg(m_port)
                         .arg(dir)
                         .toUtf8());
        config.close();
        m_radicale.setProgram(radicale);
        m_radicale.setArguments({QStringLiteral("--config"), dir + QStringLiteral("/config")});
        m_radicale.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        m_radicale.start();
        QVERIFY(m_radicale.waitForStarted());
        QVERIFY(QTest::qWaitFor(
            [this] {
                QTcpSocket s;
                s.connectToHost(QHostAddress::LocalHost, quint16(m_port));
                return s.waitForConnected(200);
            },
            15000));

        // Two contacts on the server before the account comes.
        QVERIFY(put(QStringLiteral("anna.vcf"), card(QStringLiteral("anna"), QStringLiteral("Anna"), {"TEL;TYPE=CELL:+49 30 1000"})));
        QVERIFY(put(QStringLiteral("ben.vcf"), TestUtil::withPhoto3(card(QStringLiteral("ben"), QStringLiteral("Ben")), TestUtil::jpeg(400, 300))));

        // The other side of the bus: KOnlineAccounts, screen saver, logind.
        qDBusRegisterMetaType<QList<QDBusObjectPath>>();
        const QString address = qEnvironmentVariable("DBUS_SESSION_BUS_ADDRESS");
        m_koaBus = QDBusConnection::connectToBus(address, QStringLiteral("koa"));
        m_otherBus = QDBusConnection::connectToBus(address, QStringLiteral("other"));
        QVERIFY(m_koaBus.isConnected() && m_otherBus.isConnected());
        m_account = new FakeAccount;
        m_account->apps = &m_manager.apps;
        QVERIFY(m_proxy.listen(m_port));
        m_account->url = QStringLiteral("http://127.0.0.1:%1/").arg(m_proxy.port());
        new FakeCardDav(m_account);
        m_manager.account = m_account;
        QVERIFY(m_koaBus.registerObject(QStringLiteral("/org/kde/KOnlineAccounts"), &m_manager, QDBusConnection::ExportScriptableContents | QDBusConnection::ExportAllProperties));
        QVERIFY(m_koaBus.registerObject(QStringLiteral("/org/kde/KOnlineAccounts/Accounts/") + KoaId,
                                        m_account,
                                        QDBusConnection::ExportScriptableContents | QDBusConnection::ExportAllProperties | QDBusConnection::ExportAdaptors));
        QVERIFY(m_koaBus.registerService(QStringLiteral("org.kde.KOnlineAccounts")));
        QVERIFY(m_otherBus.registerObject(QStringLiteral("/org/freedesktop/ScreenSaver"), &m_screenSaver, QDBusConnection::ExportScriptableContents));
        QVERIFY(m_otherBus.registerService(QStringLiteral("org.freedesktop.ScreenSaver")));
        QVERIFY(m_otherBus.registerObject(QStringLiteral("/org/freedesktop/login1"), &m_logind, QDBusConnection::ExportScriptableContents));
        QVERIFY(m_otherBus.registerService(QStringLiteral("org.freedesktop.login1")));

        QString error;
        QVERIFY2(m_store.open(m_home + QStringLiteral("/contacts.db"), &error), qPrintable(error));
        // The service side; logind is on the test bus, not on a system bus.
        m_wake = std::make_unique<WakeMonitor>(QDBusConnection::sessionBus(), QDBusConnection::connectToBus(address, QStringLiteral("system")));
        m_accounts = std::make_unique<OnlineAccounts>(m_store, QDBusConnection::sessionBus());
        m_engine = std::make_unique<SyncEngine>(m_store, *m_accounts, *m_wake);
        SyncEngine::Settings settings;
        settings.awakeDelayMs = 200;
        settings.changeDelayMs = 200;
        settings.batchSize = 2;
        settings.requestTimeoutMs = 10000;
        settings.followNetwork = false;
        m_engine->setSettings(settings);
    }

    void accountAndFirstSync()
    {
        // KOnlineAccounts grants access: the account appears and is
        // synchronised once the user is at the device.
        QTRY_VERIFY(m_wake->isAwake());
        QCOMPARE(m_wake->source(), WakeMonitor::Source::Fallback);
        QTRY_VERIFY((m_accountId = m_store.accountForKoaId(KoaId)) != 0);
        QTRY_COMPARE_WITH_TIMEOUT(m_engine->state(m_accountId), SyncEngine::Idle, 20000);
        QTRY_VERIFY(m_store.account(m_accountId).lastSync > 0);

        const QList<Store::AddressBook> books = m_store.addressBooks(m_accountId);
        QCOMPARE(books.size(), 1);
        m_book = books.at(0).id;
        QCOMPARE(books.at(0).name, QStringLiteral("Contacts"));
        QVERIFY(!books.at(0).readOnly);
        QVERIFY(!books.at(0).syncToken.isEmpty());
        QCOMPARE(m_store.account(m_accountId).name, QStringLiteral("test@127.0.0.1"));
        QCOMPARE(localNames(), (QStringList{QStringLiteral("Anna"), QStringLiteral("Ben")}));
        Statement photo(m_store.database(), "SELECT count(*) FROM contacts c JOIN photos p ON p.hash = c.photo_hash WHERE c.display_name = 'Ben'");
        QCOMPARE(photo.step(), Statement::Row);
        QCOMPARE(photo.int64(0), 1);
        QCOMPARE(m_manager.apps.values(), QStringList{QLatin1String(OnlineAccounts::AppId)});
        QVERIFY(m_store.hasSyncAccounts());
    }

    void serviceKeepsRunning()
    {
        // The service process with its own database: a finished run does not
        // end it, it stays while it follows a synchronised account.
        const QString program = qEnvironmentVariable("CONTACTSTORED");
        QVERIFY(QFile::exists(program));
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("XDG_DATA_HOME"), m_home + QStringLiteral("/daemon"));
        env.insert(QStringLiteral("DBUS_SYSTEM_BUS_ADDRESS"), env.value(QStringLiteral("DBUS_SESSION_BUS_ADDRESS")));
        QProcess daemon;
        daemon.setProcessEnvironment(env);
        daemon.setProcessChannelMode(QProcess::ForwardedChannels);
        QVERIFY(!QDBusConnection::sessionBus().interface()->isServiceRegistered(QLatin1String(ServiceName)));
        daemon.start(program, {QStringLiteral("--idle-timeout=1")});
        QVERIFY(daemon.waitForStarted());
        // Calls before it owns the name would activate another instance.
        QTRY_VERIFY(QDBusConnection::sessionBus().interface()->isServiceRegistered(QLatin1String(ServiceName)));
        QCOMPARE(qint64(QDBusConnection::sessionBus().interface()->servicePid(QLatin1String(ServiceName)).value()), daemon.processId());
        const auto accounts = [] {
            QDBusMessage m = QDBusMessage::createMethodCall(QLatin1String(ServiceName), QLatin1String(ObjectPath), QLatin1String(Interface), QStringLiteral("GetAccounts"));
            const QDBusMessage reply = QDBusConnection::sessionBus().call(m, QDBus::Block, 5000);
            QList<QVariantMap> out;
            if (reply.type() == QDBusMessage::ReplyMessage) {
                reply.arguments().constFirst().value<QDBusArgument>() >> out;
            }
            return out;
        };
        // Waits for the user (10 s after awake), then synchronises.
        QVERIFY(QTest::qWaitFor(
            [&] {
                const QList<QVariantMap> list = accounts();
                return list.size() == 2 && list.at(1).value(QStringLiteral("lastSync")).toLongLong() > 0
                    && list.at(1).value(QStringLiteral("state")).toUInt() == SyncEngine::Idle;
            },
            40000));
        QTest::qWait(2500);
        QCOMPARE(daemon.state(), QProcess::Running);
        const QString owner = QDBusConnection::sessionBus().interface()->serviceOwner(QLatin1String(ServiceName));
        QVERIFY(!owner.isEmpty());
        daemon.terminate();
        QVERIFY(daemon.waitForFinished(5000));
        m_manager.apps.remove(owner);
    }

    void uploadNew()
    {
        const Store::Result r = m_store.create(m_book, card(QStringLiteral("carl-1"), QStringLiteral("Carl"), {"EMAIL:carl@example.org"}));
        QVERIFY(r.ok());
        QVERIFY(local(QStringLiteral("Carl")).dirty);
        QSignalSpy states(m_engine.get(), &SyncEngine::stateChanged);
        m_engine->localChange(m_accountId);
        QTRY_VERIFY_WITH_TIMEOUT(!local(QStringLiteral("Carl")).dirty, 20000);
        QTRY_COMPARE(m_engine->state(m_accountId), SyncEngine::Idle);
        QVERIFY(serverNames().contains(QStringLiteral("carl-1.vcf")));
        QVERIFY(serverGet(QStringLiteral("carl-1.vcf")).contains("carl@example.org"));
        QVERIFY(local(QStringLiteral("Carl")).href.endsWith(QLatin1String("/contacts/carl-1.vcf")));
    }

    void serverChanges()
    {
        const QString tokenBefore = m_store.addressBooks(m_accountId).at(0).syncToken;
        QVERIFY(put(QStringLiteral("anna.vcf"), card(QStringLiteral("anna"), QStringLiteral("Anna"), {"TEL;TYPE=CELL:+49 30 1000", "TEL:+49 30 2000"})));
        QVERIFY(request("DELETE", QStringLiteral("ben.vcf")) / 100 == 2);
        QVERIFY(put(QStringLiteral("dora.vcf"), card(QStringLiteral("dora"), QStringLiteral("Dora"))));
        QCOMPARE(sync(), uint(SyncEngine::Idle));
        QCOMPARE(localNames(), (QStringList{QStringLiteral("Anna"), QStringLiteral("Carl"), QStringLiteral("Dora")}));
        QVERIFY(local(QStringLiteral("Anna")).vcard.contains(QLatin1String("2000")));
        QVERIFY(m_store.addressBooks(m_accountId).at(0).syncToken != tokenBefore);
        // The photo of Ben went with him.
        Statement photos(m_store.database(), "SELECT count(*) FROM photos");
        QCOMPARE(photos.step(), Statement::Row);
        QCOMPARE(photos.int64(0), 0);
    }

    void localDeletion()
    {
        QVERIFY(m_store.remove(local(QStringLiteral("Carl")).id).ok());
        QCOMPARE(sync(), uint(SyncEngine::Idle));
        QVERIFY(!serverNames().contains(QStringLiteral("carl-1.vcf")));
        Statement pending(m_store.database(), "SELECT count(*) FROM contacts WHERE dirty = 1");
        QCOMPARE(pending.step(), Statement::Row);
        QCOMPARE(pending.int64(0), 0);
    }

    void conflictMerges()
    {
        // Here: new name and a number; there: another name and another number.
        const Local anna = local(QStringLiteral("Anna"));
        QVERIFY(m_store
                    .update(anna.id,
                            card(QStringLiteral("anna"), QStringLiteral("Anna Here"), {"TEL;TYPE=CELL:+49 30 1000", "TEL:+49 30 2000", "TEL:+49 30 3333"}),
                            0)
                    .ok());
        QVERIFY(put(QStringLiteral("anna.vcf"), card(QStringLiteral("anna"), QStringLiteral("Anna There"), {"TEL;TYPE=CELL:+49 30 1000", "TEL:+49 30 2000", "TEL:+49 30 4444"})));
        QCOMPARE(sync(), uint(SyncEngine::Idle));

        const Local merged = local(QStringLiteral("Anna There"));
        QVERIFY(merged.id == anna.id);
        QVERIFY(!merged.dirty);
        QVERIFY(merged.vcard.contains(QLatin1String("3333")));
        QVERIFY(merged.vcard.contains(QLatin1String("4444")));
        const QByteArray onServer = serverGet(QStringLiteral("anna.vcf"));
        QVERIFY(onServer.contains("3333"));
        QVERIFY(onServer.contains("4444"));
        QVERIFY(onServer.contains("FN:Anna There"));
        const Store::Account account = m_store.account(m_accountId);
        QVERIFY2(account.note.contains(QLatin1String("Anna Here (FN")), qPrintable(account.note));
        QVERIFY(account.noteTime > 0);
    }

    void deletedHereChangedThere()
    {
        QVERIFY(m_store.remove(local(QStringLiteral("Dora")).id).ok());
        QVERIFY(put(QStringLiteral("dora.vcf"), card(QStringLiteral("dora"), QStringLiteral("Dora"), {"NOTE:changed"})));
        QCOMPARE(sync(), uint(SyncEngine::Idle));
        QVERIFY(local(QStringLiteral("Dora")).vcard.contains(QLatin1String("changed")));
        QVERIFY(serverNames().contains(QStringLiteral("dora.vcf")));
        QVERIFY(m_store.account(m_accountId).note.contains(QLatin1String("Dora")));
    }

    void changedHereDeletedThere()
    {
        const Local dora = local(QStringLiteral("Dora"));
        QVERIFY(m_store.update(dora.id, card(QStringLiteral("dora"), QStringLiteral("Dora"), {"NOTE:mine"}), 0).ok());
        QVERIFY(request("DELETE", QStringLiteral("dora.vcf")) / 100 == 2);
        QCOMPARE(sync(), uint(SyncEngine::Idle));
        QVERIFY(local(QStringLiteral("Dora")).vcard.contains(QLatin1String("mine")));
        QVERIFY(!local(QStringLiteral("Dora")).dirty);
        const QString name = serverNameFor(QStringLiteral("NOTE:mine"));
        QVERIFY(!name.isEmpty());
    }

    void invalidSyncToken()
    {
        QVERIFY(m_store.setSyncToken(m_book, QStringLiteral("http://radicale.org/ns/sync/0000"), 0).ok());
        QVERIFY(put(QStringLiteral("eve.vcf"), card(QStringLiteral("eve"), QStringLiteral("Eve"))));
        QCOMPARE(sync(), uint(SyncEngine::Idle));
        QVERIFY(localNames().contains(QStringLiteral("Eve")));
        QCOMPARE(localNames().size(), serverNames().size());
    }

    void waitsForTheUser()
    {
        // Locked: nothing runs, the request waits.
        m_screenSaver.set(true);
        QTRY_VERIFY(!m_wake->isAwake());
        QVERIFY(put(QStringLiteral("finn.vcf"), card(QStringLiteral("finn"), QStringLiteral("Finn"))));
        m_engine->requestSync(m_accountId);
        QTRY_COMPARE(m_engine->state(m_accountId), SyncEngine::Waiting);
        QTest::qWait(500);
        QVERIFY(!localNames().contains(QStringLiteral("Finn")));
        // Unlocked: it runs after the delay.
        m_screenSaver.set(false);
        QTRY_VERIFY_WITH_TIMEOUT(localNames().contains(QStringLiteral("Finn")), 20000);
        QTRY_COMPARE(m_engine->state(m_accountId), SyncEngine::Idle);

        // Suspend stops a run; after the resume it waits for the screen saver.
        QVERIFY(put(QStringLiteral("gina.vcf"), card(QStringLiteral("gina"), QStringLiteral("Gina"))));
        auto c = connect(m_engine.get(), &SyncEngine::stateChanged, this, [this](qint64, uint state) {
            if (state == SyncEngine::Running) {
                m_logind.sleep(true);
            }
        });
        m_engine->requestSync(m_accountId);
        QTRY_COMPARE(m_engine->state(m_accountId), SyncEngine::Waiting);
        disconnect(c);
        QVERIFY(!m_wake->isAwake());
        QTest::qWait(500);
        QVERIFY(!localNames().contains(QStringLiteral("Gina")));
        m_logind.sleep(false);
        QTRY_VERIFY_WITH_TIMEOUT(localNames().contains(QStringLiteral("Gina")), 20000);
        QTRY_COMPARE(m_engine->state(m_accountId), SyncEngine::Idle);
    }

#ifdef TUXLING
    void followsWakeState()
    {
        // PowerDevil with the wake state takes over from the fallback.
        QDBusConnection pd = QDBusConnection::connectToBus(qEnvironmentVariable("DBUS_SESSION_BUS_ADDRESS"), QStringLiteral("powerdevil"));
        QVERIFY(pd.registerObject(QStringLiteral("/org/kde/Solid/PowerManagement"), &m_wakeState, QDBusConnection::ExportScriptableContents | QDBusConnection::ExportAllProperties));
        QVERIFY(pd.registerService(QStringLiteral("org.kde.Solid.PowerManagement")));
        QTRY_COMPARE(m_wake->source(), WakeMonitor::Source::WakeState);
        QTRY_VERIFY(!m_wake->isAwake()); // Dark

        QVERIFY(put(QStringLiteral("hugo.vcf"), card(QStringLiteral("hugo"), QStringLiteral("Hugo"))));
        m_engine->requestSync(m_accountId);
        QTRY_COMPARE(m_engine->state(m_accountId), SyncEngine::Waiting);
        QTest::qWait(500);
        QVERIFY(!localNames().contains(QStringLiteral("Hugo")));
        m_wakeState.set(0); // Awake
        QTRY_VERIFY_WITH_TIMEOUT(localNames().contains(QStringLiteral("Hugo")), 20000);
        QTRY_COMPARE(m_engine->state(m_accountId), SyncEngine::Idle);

        // A locked screen does not matter while the wake state says Awake.
        m_screenSaver.set(true);
        QTest::qWait(200);
        QVERIFY(m_wake->isAwake());
        m_screenSaver.set(false);

        // Dark stops a run.
        QVERIFY(put(QStringLiteral("ida.vcf"), card(QStringLiteral("ida"), QStringLiteral("Ida"))));
        auto c = connect(m_engine.get(), &SyncEngine::stateChanged, this, [this](qint64, uint state) {
            if (state == SyncEngine::Running) {
                m_wakeState.set(1);
            }
        });
        m_engine->requestSync(m_accountId);
        QTRY_COMPARE(m_engine->state(m_accountId), SyncEngine::Waiting);
        disconnect(c);
        QVERIFY(!localNames().contains(QStringLiteral("Ida")));
        m_wakeState.set(0);
        QTRY_VERIFY_WITH_TIMEOUT(localNames().contains(QStringLiteral("Ida")), 20000);

        // Without PowerDevil the fallback decides again.
        QVERIFY(pd.unregisterService(QStringLiteral("org.kde.Solid.PowerManagement")));
        pd.unregisterObject(QStringLiteral("/org/kde/Solid/PowerManagement"));
        QTRY_COMPARE(m_wake->source(), WakeMonitor::Source::Fallback);
        QTRY_VERIFY(m_wake->isAwake());
        QDBusConnection::disconnectFromBus(QStringLiteral("powerdevil"));
    }
#endif

    void diskFull()
    {
        QVERIFY(put(QStringLiteral("jan.vcf"), card(QStringLiteral("jan"), QStringLiteral("Jan"))));
        const QString token = m_store.addressBooks(m_accountId).at(0).syncToken;
        SyncEngine::Settings settings = m_engine->settings();
        const qint64 reserve = settings.reserve;
        settings.reserve = std::numeric_limits<qint64>::max();
        m_engine->setSettings(settings);
        QCOMPARE(sync(), uint(SyncEngine::DiskFull));
        QVERIFY(!localNames().contains(QStringLiteral("Jan")));
        QCOMPARE(m_store.addressBooks(m_accountId).at(0).syncToken, token);
        QCOMPARE(m_store.account(m_accountId).syncState, int(SyncEngine::DiskFull));
        settings.reserve = reserve;
        m_engine->setSettings(settings);
        QCOMPARE(sync(), uint(SyncEngine::Idle));
        QVERIFY(localNames().contains(QStringLiteral("Jan")));
        QCOMPARE(m_store.account(m_accountId).syncState, 0);
    }

    void credentialsRejected()
    {
        m_account->password = QStringLiteral("wrong");
        QCOMPARE(sync(), uint(SyncEngine::AuthFailed));
        m_account->password = Password;
        QCOMPARE(sync(), uint(SyncEngine::Idle));
    }

    void accessWithdrawn()
    {
        m_account->granted = false;
        QCOMPARE(sync(), uint(SyncEngine::AuthFailed));
        // The next look at the accounts sees the account without access; its
        // contacts stay.
        m_accounts->reconcile();
        QTest::qWait(500);
        QVERIFY(m_store.accountForKoaId(KoaId) != 0);
        QCOMPARE(m_engine->state(m_accountId), SyncEngine::AuthFailed);
        QVERIFY(!localNames().isEmpty());
        m_account->granted = true;
        QCOMPARE(sync(), uint(SyncEngine::Idle));
    }

    void serverGeneratedAddressBooks()
    {
        // One address book without sync-collection (servers generate such
        // ones), one the server fails on: the first is listed in full, the
        // second waits for the next run, the account and its other address
        // books are synchronised.
        QVERIFY(makeAddressBook(QStringLiteral("recent"), QStringLiteral("Recently contacted")));
        QVERIFY(makeAddressBook(QStringLiteral("broken"), QStringLiteral("Broken")));
        QVERIFY(putPath(QStringLiteral("recent/rita.vcf"), card(QStringLiteral("rita"), QStringLiteral("Rita"))));
        QVERIFY(putPath(QStringLiteral("broken/bob.vcf"), card(QStringLiteral("bob"), QStringLiteral("Bob"))));
        QVERIFY(put(QStringLiteral("kim.vcf"), card(QStringLiteral("kim"), QStringLiteral("Kim"))));
        const QString home = QLatin1Char('/') + UserName + QLatin1Char('/');
        m_proxy.rules.insert(home + QStringLiteral("recent/"), CardDavProxy::Rule::RefuseSync);
        m_proxy.rules.insert(home + QStringLiteral("broken/"), CardDavProxy::Rule::Fail);

        QCOMPARE(sync(), uint(SyncEngine::Idle));
        const qint64 recent = bookByPath(QStringLiteral("recent"));
        const qint64 broken = bookByPath(QStringLiteral("broken"));
        QVERIFY(recent != 0 && broken != 0);
        QCOMPARE(namesIn(recent), QStringList{QStringLiteral("Rita")});
        QCOMPARE(m_engine->addressBookError(recent), QString());
        QVERIFY2(m_engine->addressBookError(broken).contains(QLatin1String("HTTP 500")), qPrintable(m_engine->addressBookError(broken)));
        QVERIFY(namesIn(broken).isEmpty());
        QVERIFY(localNames().contains(QStringLiteral("Kim")));
        QCOMPARE(m_engine->message(m_accountId), QString());
        QVERIFY(m_store.account(m_accountId).lastSync > 0);

        // The listing also takes changes and deletions.
        QVERIFY(putPath(QStringLiteral("recent/rosa.vcf"), card(QStringLiteral("rosa"), QStringLiteral("Rosa"))));
        QVERIFY(requestPath("DELETE", QStringLiteral("recent/rita.vcf")) / 100 == 2);
        QCOMPARE(sync(), uint(SyncEngine::Idle));
        QCOMPARE(namesIn(recent), QStringList{QStringLiteral("Rosa")});

        // Every address book failing fails the account.
        m_proxy.rules.insert(home + QStringLiteral("contacts/"), CardDavProxy::Rule::Fail);
        m_proxy.rules.insert(home + QStringLiteral("recent/"), CardDavProxy::Rule::Fail);
        QCOMPARE(sync(), uint(SyncEngine::Failed));
        QVERIFY(m_engine->message(m_accountId).contains(QLatin1String("HTTP 500")));

        // The server is back: everything in step, no errors left.
        m_proxy.rules.clear();
        QCOMPARE(sync(), uint(SyncEngine::Idle));
        QCOMPARE(namesIn(broken), QStringList{QStringLiteral("Bob")});
        QCOMPARE(m_engine->addressBookError(broken), QString());
        QCOMPARE(m_engine->addressBookError(m_book), QString());

        // Gone on the server, gone here.
        QVERIFY(requestPath("DELETE", QStringLiteral("recent/")) / 100 == 2);
        QVERIFY(requestPath("DELETE", QStringLiteral("broken/")) / 100 == 2);
        QCOMPARE(sync(), uint(SyncEngine::Idle));
        QCOMPARE(m_store.addressBooks(m_accountId).size(), 1);
    }

    void readOnlyAddressBook()
    {
#ifndef TUXLING
        QSKIP("needs a KDAV that reads the privileges of address books");
#endif
        // An address book the server only lets the user read.
        const QString dir = m_home + QStringLiteral("/radicale/collections/collection-root/") + UserName + QStringLiteral("/system");
        QVERIFY(QDir().mkpath(dir));
        QFile props(dir + QStringLiteral("/.Radicale.props"));
        QVERIFY(props.open(QIODevice::WriteOnly));
        props.write(R"({"tag": "VADDRESSBOOK", "D:displayname": "System"})");
        props.close();
        QFile item(dir + QStringLiteral("/sven.vcf"));
        QVERIFY(item.open(QIODevice::WriteOnly));
        item.write(card(QStringLiteral("sven"), QStringLiteral("Sven")));
        item.close();

        QCOMPARE(sync(), uint(SyncEngine::Idle));
        const qint64 system = bookByPath(QStringLiteral("system"));
        QVERIFY(system != 0);
        auto readOnly = [this, system] {
            const QList<Store::AddressBook> books = m_store.addressBooks(m_accountId);
            for (const Store::AddressBook &b : books) {
                if (b.id == system) {
                    return b.readOnly;
                }
            }
            return false;
        };
        QVERIFY(readOnly());
        QVERIFY(!m_store.addressBooks(m_accountId).isEmpty());
        QCOMPARE(namesIn(system), QStringList{QStringLiteral("Sven")});
        QCOMPARE(m_store.create(system, card(QStringLiteral("nora"), QStringLiteral("Nora"))).error, Store::Error::ReadOnly);
        QCOMPARE(m_store.setDefaultAddressBook(system).error, Store::Error::ReadOnly);

        // Changes made while the address book was taken as writable (before
        // its privileges were read): a new contact, a changed and a deleted
        // server contact, and it was the default address book.
        QFile second(dir + QStringLiteral("/sara.vcf"));
        QVERIFY(second.open(QIODevice::WriteOnly));
        second.write(card(QStringLiteral("sara"), QStringLiteral("Sara")));
        second.close();
        QCOMPARE(sync(), uint(SyncEngine::Idle));
        QCOMPARE(namesIn(system), (QStringList{QStringLiteral("Sara"), QStringLiteral("Sven")}));
        {
            Statement writable(m_store.database(), "UPDATE addressbooks SET read_only = 0 WHERE id = ?");
            writable.bind(1, system);
            QVERIFY(writable.run());
        }
        QVERIFY(m_store.setDefaultAddressBook(system).ok());
        const Store::Result nora = m_store.create(system, card(QStringLiteral("nora"), QStringLiteral("Nora")));
        QVERIFY(nora.ok());
        qint64 sven = 0;
        qint64 sara = 0;
        {
            Statement q(m_store.database(), "SELECT id, display_name FROM contacts WHERE addressbook_id = ? AND deleted = 0");
            q.bind(1, system);
            while (q.step() == Statement::Row) {
                (q.text(1) == QLatin1String("Sven") ? sven : sara) = q.int64(0);
            }
        }
        QVERIFY(sven && sara);
        QVERIFY(m_store.update(sven, card(QStringLiteral("sven"), QStringLiteral("Sven Changed")), 0).ok());
        QVERIFY(m_store.remove(sara).ok());

        // The next run reads the privileges again: the new contact stays on
        // the phone, the server keeps its contacts, nothing is uploaded.
        QCOMPARE(sync(), uint(SyncEngine::Idle));
        QVERIFY(readOnly());
        QCOMPARE(m_store.defaultAddressBook(), LocalAddressBookId);
        QCOMPARE(namesIn(system), (QStringList{QStringLiteral("Sara"), QStringLiteral("Sven")}));
        QVERIFY(namesIn(LocalAddressBookId).contains(QStringLiteral("Nora")));
        QVERIFY(!m_store.hasPendingUploads(system));
        QCOMPARE(m_engine->addressBookError(system), QString());
        QCOMPARE(QDir(dir).entryList({QStringLiteral("*.vcf")}), (QStringList{QStringLiteral("sara.vcf"), QStringLiteral("sven.vcf")}));
        {
            Statement q(m_store.database(), "SELECT id FROM contacts WHERE display_name = 'Sara' AND deleted = 0");
            QCOMPARE(q.step(), Statement::Row);
            QCOMPARE(q.int64(0), sara); // restored under its id
        }

        QVERIFY(m_store.remove(nora.id).ok());
        QVERIFY(QDir(dir).removeRecursively());
        QCOMPARE(sync(), uint(SyncEngine::Idle));
        QCOMPARE(bookByPath(QStringLiteral("system")), 0);
    }

    void requestAccount()
    {
        QString error;
        QVERIFY(m_accounts->requestAccount(QStringLiteral("wayland:abc"), &error));
        QTRY_COMPARE(m_manager.requested, QStringList{QStringLiteral("carddav|wayland:abc")});
    }

    void accountRemoved()
    {
        const QStringList before = serverNames();
        QSignalSpy changed(m_engine.get(), &SyncEngine::addressBooksChanged);
        m_koaBus.unregisterObject(QStringLiteral("/org/kde/KOnlineAccounts/Accounts/") + KoaId);
        m_manager.account = nullptr;
        Q_EMIT m_manager.accountRemoved(QDBusObjectPath(QStringLiteral("/org/kde/KOnlineAccounts/Accounts/") + KoaId));
        QTRY_COMPARE(m_store.accountForKoaId(KoaId), 0);
        QVERIFY(changed.size() > 0);
        QVERIFY(m_store.addressBooks(m_accountId).isEmpty());
        Statement left(m_store.database(), "SELECT count(*) FROM contacts WHERE addressbook_id = ? AND deleted = 0");
        left.bind(1, m_book);
        QCOMPARE(left.step(), Statement::Row);
        QCOMPARE(left.int64(0), 0);
        QVERIFY(!m_store.hasSyncAccounts());
        // Nothing was deleted on the server.
        QTest::qWait(300);
        QCOMPARE(serverNames(), before);
    }

    void accountGrantedAgain()
    {
        // KOnlineAccounts announces a new account to the application with a
        // signal without arguments.
        m_account->granted = true;
        QVERIFY(m_koaBus.registerObject(QStringLiteral("/org/kde/KOnlineAccounts/Accounts/") + KoaId,
                                        m_account,
                                        QDBusConnection::ExportScriptableContents | QDBusConnection::ExportAllProperties | QDBusConnection::ExportAdaptors));
        m_manager.account = m_account;
        const QString service = m_manager.apps.key(QLatin1String(OnlineAccounts::AppId));
        QVERIFY(!service.isEmpty());
        QVERIFY(m_koaBus.send(QDBusMessage::createTargetedSignal(service,
                                                                 QStringLiteral("/org/kde/KOnlineAccounts"),
                                                                 QStringLiteral("org.kde.KOnlineAccounts.Manager"),
                                                                 QStringLiteral("accountAccessGranted"))));
        qint64 id = 0;
        QTRY_VERIFY((id = m_store.accountForKoaId(KoaId)) != 0);
        QVERIFY(id != m_accountId);
        m_accountId = id;
        QTRY_COMPARE_WITH_TIMEOUT(m_engine->state(m_accountId), SyncEngine::Idle, 20000);
        QTRY_VERIFY(m_store.account(m_accountId).lastSync > 0);
        m_book = m_store.addressBooks(m_accountId).at(0).id;
        QCOMPARE(localNames().size(), serverNames().size());
    }

    void contactsSwitchedOff()
    {
        // The settings switch contacts off for the account: it stays, but no
        // longer has the type carddav.
        const QDBusObjectPath path(QStringLiteral("/org/kde/KOnlineAccounts/Accounts/") + KoaId);
        const QStringList before = serverNames();
        QVERIFY(!before.isEmpty());
        m_account->typeList.removeAll(QStringLiteral("carddav"));
        Q_EMIT m_manager.accountChanged(path);
        QTRY_COMPARE(m_store.accountForKoaId(KoaId), 0);
        QVERIFY(!m_store.hasSyncAccounts());
        QTest::qWait(300);
        QCOMPARE(serverNames(), before);

        // Switched on again: the account comes back and is fetched anew.
        m_account->typeList.append(QStringLiteral("carddav"));
        Q_EMIT m_manager.accountChanged(path);
        qint64 id = 0;
        QTRY_VERIFY((id = m_store.accountForKoaId(KoaId)) != 0);
        m_accountId = id;
        QTRY_COMPARE_WITH_TIMEOUT(m_engine->state(m_accountId), SyncEngine::Idle, 20000);
        QTRY_VERIFY(m_store.account(m_accountId).lastSync > 0);
        m_book = m_store.addressBooks(m_accountId).at(0).id;
        QCOMPARE(localNames().size(), before.size());
        QCOMPARE(serverNames(), before);
    }

    void cleanupTestCase()
    {
        m_engine.reset();
        m_accounts.reset();
        m_wake.reset();
        if (m_radicale.state() != QProcess::NotRunning) {
            m_radicale.terminate();
            m_radicale.waitForFinished(5000);
        }
        delete m_account;
    }
};

QTEST_GUILESS_MAIN(SyncTest)
#include "synctest.moc"
