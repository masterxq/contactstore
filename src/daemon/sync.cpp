// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "sync.h"
#include "onlineaccounts.h"
#include "wakemonitor.h"

#include <KDAV/DavCollectionsFetchJob>
#include <KDAV/DavItemCreateJob>
#include <KDAV/DavItemDeleteJob>
#include <KDAV/DavItemModifyJob>
#include <KDAV/DavItemsFetchJob>
#include <KDAV/DavItemsListJob>
#include <KDAV/DavItemsSyncJob>
#include <KDAV/DavUrl>
#include <KDAV/EtagCache>

#include <QCryptographicHash>
#include <QDateTime>
#include <QLoggingCategory>
#include <QNetworkAccessManager>
#include <QNetworkInformation>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QSet>
#include <QUuid>

#include <functional>

Q_DECLARE_LOGGING_CATEGORY(CONTACTSTORED)

namespace ContactStore
{

namespace
{
qint64 now()
{
    return QDateTime::currentSecsSinceEpoch();
}

// Resources are compared by their decoded path: servers and KDAV differ in
// what they percent-encode.
QString hrefOf(const QUrl &url)
{
    return url.path(QUrl::FullyDecoded);
}

QString hrefOf(const QString &url)
{
    return hrefOf(QUrl(url, QUrl::TolerantMode));
}

QUrl withPath(QUrl url, const QString &href)
{
    url.setPath(href, QUrl::DecodedMode);
    url.setQuery(QString());
    url.setFragment(QString());
    return url;
}

QString resourceName(const QString &uid)
{
    static const QRegularExpression plain(QStringLiteral("^[A-Za-z0-9._@-]{1,100}$"));
    if (plain.match(uid).hasMatch()) {
        return uid + QLatin1String(".vcf");
    }
    return QString::fromLatin1(QCryptographicHash::hash(uid.toUtf8(), QCryptographicHash::Sha1).toHex()) + QLatin1String(".vcf");
}

const QString VCardType = QStringLiteral("text/vcard; charset=utf-8");
}

/*
 * One run for one account: credentials, address books, then per address
 * book upload, download, and an upload of what merging left. Deleting the
 * object stops it; whatever was committed stays, the sync token only moves
 * at the end of an address book.
 */
class SyncRun : public QObject
{
    Q_OBJECT

public:
    SyncRun(SyncEngine &engine, qint64 account, bool discover)
        : m_engine(engine)
        , m_store(engine.m_store)
        , m_account(account)
        , m_discover(discover)
    {
        m_timeout.setSingleShot(true);
        connect(&m_timeout, &QTimer::timeout, this, [this] {
            delete m_job;
            fail(SyncEngine::Failed, QStringLiteral("the server did not answer in time"));
        });
    }

    ~SyncRun() override
    {
        delete m_job;
        forgetCredentials();
    }

    void start()
    {
        m_engine.m_accounts.credentials(m_account, [self = QPointer<SyncRun>(this)](const OnlineAccounts::Credentials &c) {
            if (self) {
                self->haveCredentials(c);
            }
        });
    }

Q_SIGNALS:
    // bookErrors: address books of the run -> error, empty when it worked.
    void finished(ContactStore::SyncEngine::State state,
                  const QString &message,
                  const QList<ContactStore::Store::Note> &notes,
                  const QHash<qint64, QString> &bookErrors);

private:
    using Handler = std::function<void(KDAV::DavJobBase *)>;

    void haveCredentials(const OnlineAccounts::Credentials &c)
    {
        if (c.error != OnlineAccounts::Credentials::Error::None) {
            fail(c.error == OnlineAccounts::Credentials::Error::AccessDenied ? SyncEngine::AuthFailed : SyncEngine::Failed, c.message);
            return;
        }
        m_base = c.url;
        const QString name = c.userName + QLatin1Char('@') + c.url.host();
        const Store::Result r = m_store.setAccountName(m_account, name);
        if (r.changedAddressBooks) {
            Q_EMIT m_engine.addressBooksChanged();
        }
        if (m_discover || m_store.addressBooks(m_account).isEmpty()) {
            discover();
        } else {
            nextAddressBook();
        }
    }

    void run(KDAV::DavJobBase *job, Handler handler)
    {
        m_job = job;
        connect(job, &KJob::result, this, [this, handler](KJob *j) {
            m_timeout.stop();
            m_job = nullptr;
            handler(static_cast<KDAV::DavJobBase *>(j));
        });
        job->start();
        if (!m_nam) {
            if (auto *reply = job->findChild<QNetworkReply *>()) {
                m_nam = reply->manager();
            }
        }
        m_timeout.start(m_engine.m_settings.requestTimeoutMs);
    }

    // An HTTP error about one address book ends only that address book: the
    // others are synchronised. Errors without an answer of the server
    // (network, timeout), a refused sign-in and errors before the address
    // books end the run.
    bool jobFailed(KDAV::DavJobBase *job, const QString &what)
    {
        if (!job->error()) {
            return false;
        }
        const int code = job->latestResponseCode();
        QString text = what + QLatin1String(": ");
        if (code > 0) {
            text += QStringLiteral("HTTP %1, ").arg(code);
        }
        text += job->errorString().isEmpty() ? job->errorText() : job->errorString();
        if (m_book.id != 0 && code >= 400 && code != 401) {
            bookFailed(text);
        } else {
            fail(code == 401 || code == 403 ? SyncEngine::AuthFailed : SyncEngine::Failed, text);
        }
        return true;
    }

    void bookFailed(const QString &message)
    {
        qCWarning(CONTACTSTORED).noquote() << "account" << m_account << "address book" << m_book.id << "not synchronised:" << message;
        m_bookErrors.insert(m_book.id, message);
        ++m_failedBooks;
        nextAddressBook();
    }

    // Address books

    void discover()
    {
        auto *job = new KDAV::DavCollectionsFetchJob(KDAV::DavUrl(m_base, KDAV::CardDav));
        run(job, [this](KDAV::DavJobBase *j) {
            auto *job = static_cast<KDAV::DavCollectionsFetchJob *>(j);
            if (jobFailed(job, QStringLiteral("address book lookup"))) {
                return;
            }
            const KDAV::DavCollection::List collections = job->collections();
            QHash<QString, Store::AddressBook> local;
            const QList<Store::AddressBook> books = m_store.addressBooks(m_account);
            for (const Store::AddressBook &b : books) {
                local.insert(b.remoteUrl, b);
            }
            bool changed = false;
            QSet<QString> seen;
            for (const KDAV::DavCollection &c : collections) {
                if (!(c.contentTypes() & KDAV::DavCollection::Contacts)) {
                    continue;
                }
                const QString url = c.url().url().adjusted(QUrl::RemoveUserInfo).toString();
                if (seen.contains(url)) {
                    continue;
                }
                seen.insert(url);
                const KDAV::Privileges p = c.privileges();
                const bool readOnly = p != KDAV::None && !(p & (KDAV::All | KDAV::Write | KDAV::WriteContent | KDAV::Bind));
                const QString name = c.displayName().isEmpty() ? QUrl(url).fileName() : c.displayName();
                Store::Result r;
                if (local.contains(url)) {
                    r = m_store.updateAddressBook(local.value(url).id, name, readOnly);
                } else {
                    r = m_store.addAddressBook(m_account, url, name, readOnly);
                    qCInfo(CONTACTSTORED) << "account" << m_account << "address book" << url;
                }
                if (!r.ok()) {
                    fail(r.error == Store::Error::DiskFull ? SyncEngine::DiskFull : SyncEngine::Failed, r.message);
                    return;
                }
                changed |= r.changedAddressBooks;
            }
            for (const Store::AddressBook &b : books) {
                if (seen.contains(b.remoteUrl)) {
                    continue;
                }
                if (m_store.hasPendingUploads(b.id)) {
                    qCWarning(CONTACTSTORED) << "address book" << b.remoteUrl << "is gone on the server; kept for its local changes";
                    continue;
                }
                qCInfo(CONTACTSTORED) << "address book" << b.remoteUrl << "is gone on the server";
                const Store::Result r = m_store.removeAddressBook(b.id);
                if (!r.ok()) {
                    fail(SyncEngine::Failed, r.message);
                    return;
                }
                changed = true;
                Q_EMIT m_engine.contactsChanged();
            }
            m_engine.m_lastDiscovery.insert(m_account, now());
            if (changed) {
                Q_EMIT m_engine.addressBooksChanged();
            }
            nextAddressBook();
        });
    }

    void nextAddressBook()
    {
        if (m_books.isEmpty() && !m_booksLoaded) {
            m_books = m_store.addressBooks(m_account);
            m_booksLoaded = true;
        }
        if (m_books.isEmpty()) {
            finish();
            return;
        }
        m_book = m_books.takeFirst();
        m_collection = QUrl(m_book.remoteUrl);
        m_collection.setUserName(m_base.userName());
        m_collection.setPassword(m_base.password());
        m_uploadPass = 0;
        upload();
    }

    // Upload

    void upload()
    {
        ++m_uploadPass;
        if (m_book.readOnly && m_uploadPass == 1 && m_store.hasPendingUploads(m_book.id)) {
            const Store::Result r = m_store.settleReadOnly(m_book.id, &m_notes);
            if (!stored(r)) {
                return;
            }
            if (r.changedContacts) {
                // The server state of the dropped changes comes with a full fetch.
                m_book.syncToken.clear();
                Q_EMIT m_engine.contactsChanged();
            }
        }
        m_uploads = m_book.readOnly ? QList<Store::Pending>() : m_store.pendingUploads(m_book.id);
        nextUpload();
    }

    void nextUpload()
    {
        if (m_uploads.isEmpty()) {
            if (m_uploadPass == 1) {
                fetch(m_book.syncToken);
            } else {
                bookDone();
            }
            return;
        }
        const Store::Pending p = m_uploads.takeFirst();
        if (p.deleted) {
            uploadDeletion(p);
        } else if (p.href.isEmpty()) {
            uploadNew(p, resourceName(p.uid));
        } else {
            uploadChange(p);
        }
    }

    bool stored(const Store::Result &r)
    {
        if (r.ok()) {
            return true;
        }
        fail(r.error == Store::Error::DiskFull ? SyncEngine::DiskFull : SyncEngine::Failed, r.message);
        return false;
    }

    void uploadDeletion(const Store::Pending &p)
    {
        const KDAV::DavItem item(KDAV::DavUrl(withPath(m_collection, p.href), KDAV::CardDav), QString(), QByteArray(), p.etag);
        run(new KDAV::DavItemDeleteJob(item), [this, p](KDAV::DavJobBase *j) {
            auto *job = static_cast<KDAV::DavItemDeleteJob *>(j);
            const int code = job->latestResponseCode();
            if (job->error() && job->hasConflict()) {
                // Changed on the server since: that change wins, the contact
                // comes back.
                const KDAV::DavItem fresh = job->freshItem();
                if (!fresh.data().isEmpty()) {
                    if (!takeOver({{p.href, fresh.etag(), fresh.data()}}, {})) {
                        return;
                    }
                } else if (!stored(m_store.markUploaded(p.id, p.serial, QString(), QString()))) {
                    return;
                }
            } else if (job->error() && code != 404 && code != 410) {
                jobFailed(job, QStringLiteral("delete"));
                return;
            } else if (!stored(m_store.markUploaded(p.id, p.serial, QString(), QString()))) {
                return;
            }
            nextUpload();
        });
    }

    void uploadNew(const Store::Pending &p, const QString &name, bool retried = false)
    {
        QString path = m_collection.path(QUrl::FullyDecoded);
        if (!path.endsWith(QLatin1Char('/'))) {
            path += QLatin1Char('/');
        }
        const KDAV::DavItem item(KDAV::DavUrl(withPath(m_collection, path + name), KDAV::CardDav), VCardType, p.vcard, QString());
        run(new KDAV::DavItemCreateJob(item), [this, p, retried](KDAV::DavJobBase *j) {
            auto *job = static_cast<KDAV::DavItemCreateJob *>(j);
            if (job->error() && job->hasConflict() && !retried) {
                // Another resource has that name.
                uploadNew(p, QUuid::createUuid().toString(QUuid::WithoutBraces) + QLatin1String(".vcf"), true);
                return;
            }
            if (jobFailed(job, QStringLiteral("upload"))) {
                return;
            }
            if (!stored(m_store.markUploaded(p.id, p.serial, hrefOf(job->item().url().url()), job->item().etag()))) {
                return;
            }
            nextUpload();
        });
    }

    void uploadChange(const Store::Pending &p)
    {
        const KDAV::DavItem item(KDAV::DavUrl(withPath(m_collection, p.href), KDAV::CardDav), VCardType, p.vcard, p.etag);
        run(new KDAV::DavItemModifyJob(item), [this, p](KDAV::DavJobBase *j) {
            auto *job = static_cast<KDAV::DavItemModifyJob *>(j);
            const int code = job->latestResponseCode();
            if (job->error() && job->hasConflict()) {
                const KDAV::DavItem fresh = job->freshItem();
                if (!fresh.data().isEmpty()) {
                    // Merged now, uploaded in the second pass.
                    if (!takeOver({{p.href, fresh.etag(), fresh.data()}}, {})) {
                        return;
                    }
                } else if (!stored(m_store.unlinkRemote(p.id))) {
                    return;
                }
            } else if (job->error() && (code == 404 || code == 410)) {
                // Deleted on the server, changed here: created anew.
                if (!stored(m_store.unlinkRemote(p.id))) {
                    return;
                }
            } else if (jobFailed(job, QStringLiteral("upload"))) {
                return;
            } else if (!stored(m_store.markUploaded(p.id, p.serial, hrefOf(job->item().url().url()), job->item().etag()))) {
                return;
            }
            nextUpload();
        });
    }

    // Download

    void fetch(const QString &token)
    {
        auto *job = new KDAV::DavItemsSyncJob(KDAV::DavUrl(m_collection, KDAV::CardDav), token);
        run(job, [this, token](KDAV::DavJobBase *j) {
            auto *job = static_cast<KDAV::DavItemsSyncJob *>(j);
            const int code = job->latestResponseCode();
            if (job->error() && code != 401 && code >= 400 && code < 500 && !token.isEmpty()) {
                // The token is no longer valid (RFC 6578 valid-sync-token).
                qCInfo(CONTACTSTORED) << "sync token of" << m_book.remoteUrl << "refused, full sync";
                fetch(QString());
                return;
            }
            if (job->error() && code != 401 && (code == 400 || code == 403 || code == 405 || code == 415 || code == 501)) {
                // No sync-collection on this collection (e.g. address books
                // a server generates): the listing of all resources.
                qCInfo(CONTACTSTORED) << "address book" << m_book.id << "refused sync-collection, HTTP" << code << "- listing";
                list();
                return;
            }
            if (jobFailed(job, QStringLiteral("sync"))) {
                return;
            }
            QHash<QString, QString> server;
            const KDAV::DavItem::List items = job->changedItems();
            for (const KDAV::DavItem &item : items) {
                server.insert(hrefOf(item.url().url()), item.etag());
            }
            QStringList deleted;
            const QStringList gone = job->deletedItems();
            for (const QString &url : gone) {
                deleted.append(hrefOf(url));
            }
            compare(server, deleted, token.isEmpty(), job->newSyncToken());
        });
    }

    // Servers without sync-collection: the whole listing.
    void list()
    {
        // No content type filter: KDAV lists CardDAV resources as
        // text/directory and refuses the job if the filter does not match it.
        auto *job = new KDAV::DavItemsListJob(KDAV::DavUrl(m_collection, KDAV::CardDav), std::make_shared<KDAV::EtagCache>());
        run(job, [this](KDAV::DavJobBase *j) {
            auto *job = static_cast<KDAV::DavItemsListJob *>(j);
            if (jobFailed(job, QStringLiteral("listing"))) {
                return;
            }
            QHash<QString, QString> server;
            const KDAV::DavItem::List items = job->items();
            for (const KDAV::DavItem &item : items) {
                server.insert(hrefOf(item.url().url()), item.etag());
            }
            compare(server, {}, true, QString());
        });
    }

    void compare(const QHash<QString, QString> &server, QStringList deleted, bool complete, const QString &newToken)
    {
        const QHash<QString, QString> local = m_store.remoteEtags(m_book.id);
        m_fetch.clear();
        for (auto it = server.cbegin(); it != server.cend(); ++it) {
            if (it.value().isEmpty() || local.value(it.key()) != it.value()) {
                m_fetch.append(it.key());
            }
        }
        if (complete) {
            for (auto it = local.cbegin(); it != local.cend(); ++it) {
                if (!server.contains(it.key())) {
                    deleted.append(it.key());
                }
            }
        }
        m_deleted = deleted;
        m_newToken = newToken;
        nextBatch();
    }

    void nextBatch()
    {
        if (m_fetch.isEmpty()) {
            if (!m_deleted.isEmpty() && !takeOver({}, std::exchange(m_deleted, {}))) {
                return;
            }
            if (!stored(m_store.setSyncToken(m_book.id, m_newToken, now()))) {
                return;
            }
            if (!m_book.readOnly && m_store.hasPendingUploads(m_book.id)) {
                upload();
            } else {
                bookDone();
            }
            return;
        }
        QStringList urls;
        while (!m_fetch.isEmpty() && urls.size() < m_engine.m_settings.batchSize) {
            urls.append(withPath(m_collection, m_fetch.takeFirst()).toString());
        }
        auto *job = new KDAV::DavItemsFetchJob(KDAV::DavUrl(m_collection, KDAV::CardDav), urls);
        run(job, [this](KDAV::DavJobBase *j) {
            auto *job = static_cast<KDAV::DavItemsFetchJob *>(j);
            if (jobFailed(job, QStringLiteral("download"))) {
                return;
            }
            QList<Store::RemoteItem> batch;
            const KDAV::DavItem::List items = job->items();
            for (const KDAV::DavItem &item : items) {
                batch.append({hrefOf(item.url().url()), item.etag(), item.data()});
            }
            if (takeOver(batch, {})) {
                nextBatch();
            }
        });
    }

    // Applies server data in one transaction, after the check for space.
    bool takeOver(const QList<Store::RemoteItem> &items, const QStringList &deletions)
    {
        if (!m_store.hasFreeSpace(m_engine.m_settings.reserve)) {
            fail(SyncEngine::DiskFull, QStringLiteral("not enough free storage"));
            return false;
        }
        const Store::Result r = m_store.applyRemoteBatch(m_book.id, items, deletions, &m_notes);
        if (!stored(r)) {
            return false;
        }
        if (r.changedContacts) {
            Q_EMIT m_engine.contactsChanged();
        }
        return true;
    }

    void bookDone()
    {
        m_bookErrors.insert(m_book.id, QString());
        ++m_doneBooks;
        nextAddressBook();
    }

    // The account failed only if none of its address books could be
    // synchronised.
    void finish()
    {
        forgetCredentials();
        if (m_failedBooks > 0 && m_doneBooks == 0) {
            const QString last = m_bookErrors.value(m_book.id);
            Q_EMIT finished(SyncEngine::Failed,
                            m_failedBooks == 1 ? last : QStringLiteral("%1 address books failed, last: %2").arg(m_failedBooks).arg(last),
                            m_notes,
                            m_bookErrors);
            return;
        }
        Q_EMIT finished(SyncEngine::Idle, QString(), m_notes, m_bookErrors);
    }

    void fail(SyncEngine::State state, const QString &message)
    {
        m_timeout.stop();
        forgetCredentials();
        Q_EMIT finished(state, message, m_notes, m_bookErrors);
    }

    void forgetCredentials()
    {
        m_base = QUrl();
        m_collection = QUrl();
        if (m_nam) {
            // Drops the cached credentials and closes the connections.
            m_nam->clearAccessCache();
        }
    }

    SyncEngine &m_engine;
    Store &m_store;
    const qint64 m_account;
    const bool m_discover;
    QUrl m_base;
    QPointer<KDAV::DavJobBase> m_job;
    QPointer<QNetworkAccessManager> m_nam;
    QTimer m_timeout;
    QList<Store::AddressBook> m_books;
    bool m_booksLoaded = false;
    Store::AddressBook m_book;
    QUrl m_collection;
    int m_uploadPass = 0;
    QList<Store::Pending> m_uploads;
    QStringList m_fetch;
    QStringList m_deleted;
    QString m_newToken;
    QList<Store::Note> m_notes;
    QHash<qint64, QString> m_bookErrors;
    int m_doneBooks = 0;
    int m_failedBooks = 0;
};

SyncEngine::SyncEngine(Store &store, OnlineAccounts &accounts, WakeMonitor &wake, QObject *parent)
    : QObject(parent)
    , m_store(store)
    , m_accounts(accounts)
    , m_wake(wake)
{
    const QList<Store::Account> all = m_store.accounts();
    for (const Store::Account &a : all) {
        if (a.kind != QLatin1String("local") && a.syncState != Idle) {
            m_status.insert(a.id, {State(a.syncState), a.lastError});
        }
    }

    m_awakeTimer.setSingleShot(true);
    connect(&m_awakeTimer, &QTimer::timeout, this, [this] {
        enqueueDue();
        kick();
    });
    m_intervalTimer.setInterval(60 * 1000);
    connect(&m_intervalTimer, &QTimer::timeout, this, [this] {
        enqueueDue();
        kick();
    });
    m_changeTimer.setSingleShot(true);
    connect(&m_changeTimer, &QTimer::timeout, this, [this] {
        for (const qint64 account : std::exchange(m_changed, {})) {
            enqueue(account, false);
        }
        kick();
    });

    connect(&m_wake, &WakeMonitor::awakeChanged, this, &SyncEngine::onAwakeChanged);
    connect(&m_accounts, &OnlineAccounts::accountAdded, this, [this](qint64 account) {
        enqueue(account, true);
        kick();
    });
    connect(&m_accounts, &OnlineAccounts::accountRemoved, this, &SyncEngine::onAccountRemoved);
    connect(&m_accounts, &OnlineAccounts::accessLost, this, &SyncEngine::onAccessLost);

    if (QNetworkInformation::loadBackendByFeatures(QNetworkInformation::Feature::Reachability)) {
        connect(QNetworkInformation::instance(), &QNetworkInformation::reachabilityChanged, this, [this] {
            if (!m_settings.followNetwork) {
                return;
            }
            if (isOnline()) {
                kick();
            } else if (m_run) {
                abort(Waiting);
            }
        });
    }
    if (m_wake.isAwake()) {
        onAwakeChanged(true);
    }
}

SyncEngine::~SyncEngine()
{
    delete m_run;
}

void SyncEngine::setSettings(const Settings &settings)
{
    m_settings = settings;
}

QString SyncEngine::addressBookError(qint64 addressBook) const
{
    return m_bookErrors.value(addressBook);
}

SyncEngine::State SyncEngine::state(qint64 account) const
{
    return m_status.value(account).state;
}

QString SyncEngine::message(qint64 account) const
{
    return m_status.value(account).message;
}

bool SyncEngine::isOnline() const
{
    if (!m_settings.followNetwork || !QNetworkInformation::instance()) {
        return true;
    }
    return QNetworkInformation::instance()->reachability() != QNetworkInformation::Reachability::Disconnected;
}

bool SyncEngine::canRun() const
{
    return m_wake.isAwake() && isOnline();
}

bool SyncEngine::isSyncAccount(qint64 account)
{
    const Store::Account a = m_store.account(account);
    return a.id != 0 && a.kind != QLatin1String("local");
}

void SyncEngine::setState(qint64 account, State state, const QString &message)
{
    Status &s = m_status[account];
    if (s.state == state && s.message == message) {
        return;
    }
    s = {state, message};
    Q_EMIT stateChanged(account, state, message);
}

bool SyncEngine::requestSync(qint64 account)
{
    if (account == 0) {
        const QList<Store::Account> all = m_store.accounts();
        for (const Store::Account &a : all) {
            if (a.kind != QLatin1String("local") && a.enabled) {
                enqueue(a.id, true);
            }
        }
    } else {
        if (!isSyncAccount(account)) {
            return false;
        }
        enqueue(account, true);
    }
    kick();
    return true;
}

void SyncEngine::localChange(qint64 account)
{
    if (account == 0 || !isSyncAccount(account)) {
        return;
    }
    if (!m_changed.contains(account)) {
        m_changed.append(account);
    }
    m_changeTimer.start(m_settings.changeDelayMs);
}

void SyncEngine::enqueue(qint64 account, bool discover)
{
    // A request during the run of the account is taken by the next run.
    if (!m_pending.contains(account)) {
        m_pending.append(account);
    }
    if (discover || now() - m_lastDiscovery.value(account) >= m_settings.discoveryInterval) {
        m_discover.insert(account, true);
    }
}

void SyncEngine::enqueueDue()
{
    const qint64 time = now();
    const QList<Store::Account> all = m_store.accounts();
    for (const Store::Account &a : all) {
        if (a.kind == QLatin1String("local") || !a.enabled) {
            continue;
        }
        const qint64 interval = a.syncInterval > 0 ? a.syncInterval : m_settings.interval;
        if (time - qMax(a.lastSync, m_lastAttempt.value(a.id)) >= interval) {
            enqueue(a.id, false);
        }
    }
}

void SyncEngine::kick()
{
    if (m_run) {
        return;
    }
    // Drop what can no longer run.
    m_pending.removeIf([this](qint64 account) {
        const Store::Account a = m_store.account(account);
        return a.id == 0 || a.kind == QLatin1String("local") || !a.enabled;
    });
    if (m_pending.isEmpty()) {
        return;
    }
    if (!canRun()) {
        for (const qint64 account : std::as_const(m_pending)) {
            setState(account, Waiting);
        }
        return;
    }
    const qint64 account = m_pending.takeFirst();
    const bool discover = m_discover.take(account);
    m_runAccount = account;
    m_lastAttempt.insert(account, now());
    auto *run = new SyncRun(*this, account, discover);
    m_run = run;
    connect(run,
            &SyncRun::finished,
            this,
            [this, run](State state, const QString &message, const QList<Store::Note> &notes, const QHash<qint64, QString> &bookErrors) {
                if (run == m_run) {
                    for (auto it = bookErrors.cbegin(); it != bookErrors.cend(); ++it) {
                        if (it.value().isEmpty()) {
                            m_bookErrors.remove(it.key());
                        } else {
                            m_bookErrors.insert(it.key(), it.value());
                        }
                    }
                    runFinished(state, message, notes);
                }
            });
    setState(account, Running);
    qCInfo(CONTACTSTORED) << "sync of account" << account << "started";
    run->start();
}

void SyncEngine::abort(State newState)
{
    if (!m_run) {
        return;
    }
    const qint64 account = m_runAccount;
    delete m_run;
    m_runAccount = 0;
    qCInfo(CONTACTSTORED) << "sync of account" << account << "stopped";
    if (newState == Waiting && !m_pending.contains(account)) {
        m_pending.prepend(account);
    }
    setState(account, newState);
}

void SyncEngine::runFinished(State state, const QString &message, const QList<Store::Note> &notes)
{
    SyncRun *run = m_run;
    const qint64 account = m_runAccount;
    run->deleteLater();
    m_run = nullptr;
    m_runAccount = 0;

    const qint64 time = now();
    if (!notes.isEmpty()) {
        QStringList parts;
        for (const Store::Note &n : notes) {
            qCInfo(CONTACTSTORED).noquote() << "account" << account << "contact" << n.id << n.name << "-" << n.text;
            QStringList fields;
            for (const QString &c : n.text.split(QStringLiteral("; "))) {
                fields.append(c.section(QLatin1Char(':'), 0, 0));
            }
            parts.append(n.name + QStringLiteral(" (") + fields.join(QStringLiteral(", ")) + QLatin1Char(')'));
        }
        QString note = QStringLiteral("%1 conflict(s), server values kept: %2").arg(notes.size()).arg(parts.join(QStringLiteral("; ")));
        if (note.size() > 500) {
            note = note.left(497) + QStringLiteral("...");
        }
        m_store.setSyncNote(account, note, time);
    }
    if (state == Idle) {
        qCInfo(CONTACTSTORED) << "sync of account" << account << "done";
    } else {
        qCWarning(CONTACTSTORED).noquote() << "sync of account" << account << "failed:" << message;
    }
    m_store.setSyncOutcome(account, state, message, time);
    m_store.checkpoint();
    setState(account, state, message);
    kick();
}

void SyncEngine::onAwakeChanged(bool awake)
{
    if (awake) {
        // Also what waited runs only after the delay: the user came back
        // for something else.
        m_awakeTimer.start(m_settings.awakeDelayMs);
        m_intervalTimer.start();
        return;
    }
    m_awakeTimer.stop();
    m_intervalTimer.stop();
    abort(Waiting);
    for (const qint64 account : std::as_const(m_pending)) {
        setState(account, Waiting);
    }
}

void SyncEngine::onAccountRemoved(qint64 account)
{
    if (m_run && m_runAccount == account) {
        delete m_run;
        m_runAccount = 0;
    }
    m_pending.removeAll(account);
    m_changed.removeAll(account);
    m_status.remove(account);
    m_lastAttempt.remove(account);
    m_lastDiscovery.remove(account);
    QSet<qint64> books;
    const QList<Store::AddressBook> all = m_store.addressBooks();
    for (const Store::AddressBook &b : all) {
        books.insert(b.id);
    }
    m_bookErrors.removeIf([&books](const QHash<qint64, QString>::iterator it) {
        return !books.contains(it.key());
    });
    Q_EMIT contactsChanged();
    Q_EMIT addressBooksChanged();
    kick();
}

void SyncEngine::onAccessLost(qint64 account)
{
    const QString message = QStringLiteral("KOnlineAccounts no longer grants access to this account");
    m_store.setSyncOutcome(account, AuthFailed, message, now());
    if (m_run && m_runAccount == account) {
        abort(AuthFailed);
    }
    m_pending.removeAll(account);
    setState(account, AuthFailed, message);
}

}

#include "sync.moc"
#include "moc_sync.cpp"
