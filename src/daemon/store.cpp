// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "store.h"
#include "schema.h"

#include <QBuffer>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QLoggingCategory>
#include <QRegularExpression>
#include <QUuid>

#include <sys/statvfs.h>

Q_DECLARE_LOGGING_CATEGORY(CONTACTSTORED)

namespace ContactStore
{

namespace
{
qint64 now()
{
    return QDateTime::currentSecsSinceEpoch();
}

QString newUid()
{
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

QByteArray thumbnailFor(const QByteArray &photo, int size)
{
    QImage image;
    if (!image.loadFromData(photo) || (image.width() <= size && image.height() <= size)) {
        return QByteArray();
    }
    const QImage scaled = image.scaled(size, size, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    QByteArray out;
    QBuffer buffer(&out);
    buffer.open(QIODevice::WriteOnly);
    if (scaled.hasAlphaChannel()) {
        scaled.save(&buffer, "PNG");
    } else {
        scaled.save(&buffer, "JPEG", 85);
    }
    return out;
}

struct Row {
    bool found = false;
    qint64 addressBook = 0;
    qint64 serial = 0;
    bool deleted = false;
    bool dirty = false;
    QString uid;
    QString href;
    QString vcard;
    QString photoHash;
};

Row loadRow(Database &db, qint64 id)
{
    Row r;
    Statement q(db, "SELECT addressbook_id, serial, deleted, dirty, uid, href, vcard, photo_hash FROM contacts WHERE id = ?");
    q.bind(1, id);
    if (q.step() == Statement::Row) {
        r.found = true;
        r.addressBook = q.int64(0);
        r.serial = q.int64(1);
        r.deleted = q.int64(2) != 0;
        r.dirty = q.int64(3) != 0;
        r.uid = q.text(4);
        r.href = q.text(5);
        r.vcard = q.text(6);
        r.photoHash = q.text(7);
    }
    return r;
}

bool uidTaken(Database &db, qint64 addressBook, const QString &uid, qint64 exceptId = 0)
{
    Statement q(db, "SELECT 1 FROM contacts WHERE addressbook_id = ? AND uid = ? AND deleted = 0 AND id != ?");
    q.bind(1, addressBook).bind(2, uid).bind(3, exceptId);
    return q.step() == Statement::Row;
}
}

bool Store::open(const QString &path, QString *error)
{
    m_path = path;
    QDir().mkpath(QFileInfo(path).absolutePath());
    if (!m_db.open(path, Database::Mode::Write) || !Schema::configureWriter(m_db) || !Schema::createOrUpgrade(m_db, error)) {
        if (error && error->isEmpty()) {
            *error = m_db.errorText();
        }
        return false;
    }
    if (meta(QStringLiteral("home_region")).isEmpty()) {
        setMeta(QStringLiteral("home_region"), PhoneNumbers::systemRegion());
    }
    if (!updateSortKeys()) {
        // The old keys still sort; the next start tries again.
        qCWarning(CONTACTSTORED) << "cannot update the sort keys:" << m_db.errorText();
    }
    return true;
}

namespace
{
// Version of the definition of contacts.sort_key (ParsedContact::sortKey).
constexpr int SortKeyVersion = 1;
}

bool Store::updateSortKeys()
{
    if (meta(QStringLiteral("sort_key_version")).toInt() == SortKeyVersion) {
        return true;
    }
    Transaction t(m_db);
    if (!t.isActive()) {
        return false;
    }
    QList<QPair<qint64, QString>> changed;
    {
        Statement q(m_db, "SELECT id, vcard, sort_key FROM contacts WHERE deleted = 0");
        while (q.step() == Statement::Row) {
            const std::optional<ParsedContact> c = VCard::parse(q.text(1).toUtf8());
            if (c && c->sortKey != q.text(2)) {
                changed.append({q.int64(0), c->sortKey});
            }
        }
    }
    if (!changed.isEmpty()) {
        // One serial for all: readers take the new keys as changes.
        const qint64 serial = nextSerial();
        if (serial < 0) {
            return false;
        }
        Statement u(m_db, "UPDATE contacts SET sort_key = ?, serial = ? WHERE id = ?");
        for (const auto &[id, key] : std::as_const(changed)) {
            u.reset();
            u.bind(1, key).bind(2, serial).bind(3, id);
            if (!u.run()) {
                return false;
            }
        }
    }
    return setMeta(QStringLiteral("sort_key_version"), QString::number(SortKeyVersion)) && t.commit();
}

QString Store::meta(const QString &key)
{
    Statement q(m_db, "SELECT value FROM meta WHERE key = ?");
    q.bind(1, key);
    return q.step() == Statement::Row ? q.text(0) : QString();
}

bool Store::setMeta(const QString &key, const QString &value)
{
    Statement q(m_db, "INSERT INTO meta (key, value) VALUES (?, ?) ON CONFLICT (key) DO UPDATE SET value = excluded.value");
    q.bind(1, key).bind(2, value);
    return q.run();
}

qint64 Store::serial()
{
    return meta(QStringLiteral("serial")).toLongLong();
}

qint64 Store::defaultAddressBook()
{
    return meta(QStringLiteral("default_addressbook")).toLongLong();
}

QString Store::homeRegion()
{
    return meta(QStringLiteral("home_region"));
}

PhoneNumbers &Store::phones()
{
    const QString region = homeRegion();
    if (!m_phones || m_phones->region() != (region.isEmpty() ? QStringLiteral("ZZ") : region)) {
        m_phones = std::make_unique<PhoneNumbers>(region);
    }
    return *m_phones;
}

Store::Result Store::fail(Error error, const QString &message)
{
    Result r;
    r.error = error;
    r.message = message;
    return r;
}

Store::Result Store::dbError()
{
    return fail(m_db.diskFull() ? Error::DiskFull : Error::Failed, m_db.errorText());
}

Store::AddressBookState Store::addressBookState(qint64 id)
{
    AddressBookState s;
    Statement q(m_db, "SELECT b.read_only, a.kind FROM addressbooks b JOIN accounts a ON a.id = b.account_id WHERE b.id = ?");
    q.bind(1, id);
    if (q.step() == Statement::Row) {
        s.exists = true;
        s.readOnly = q.int64(0) != 0;
        s.local = q.text(1) == QLatin1String("local");
    }
    return s;
}

qint64 Store::nextSerial()
{
    Statement q(m_db, "UPDATE meta SET value = value + 1 WHERE key = 'serial' RETURNING value");
    if (q.step() != Statement::Row) {
        return -1;
    }
    const qint64 serial = q.int64(0);
    return q.step() == Statement::Done ? serial : -1;
}

bool Store::storePhoto(const ParsedContact &c, QString *hash)
{
    if (c.photo.isEmpty()) {
        *hash = QString();
        return true;
    }
    *hash = QString::fromLatin1(QCryptographicHash::hash(c.photo, QCryptographicHash::Sha256).toHex());
    Statement exists(m_db, "SELECT 1 FROM photos WHERE hash = ?");
    exists.bind(1, *hash);
    const Statement::Result r = exists.step();
    if (r == Statement::Row) {
        return true;
    }
    if (r == Statement::Error) {
        return false;
    }
    Statement q(m_db, "INSERT INTO photos (hash, data, mime, thumb) VALUES (?, ?, ?, ?)");
    q.bind(1, *hash).bindBlob(2, c.photo).bind(3, c.photoMime).bindBlob(4, thumbnailFor(c.photo, ThumbnailSize));
    return q.run();
}

bool Store::writeIndex(qint64 id, const ParsedContact &c)
{
    Statement delPhones(m_db, "DELETE FROM phones WHERE contact_id = ?");
    Statement delEmails(m_db, "DELETE FROM emails WHERE contact_id = ?");
    delPhones.bind(1, id);
    delEmails.bind(1, id);
    if (!delPhones.run() || !delEmails.run()) {
        return false;
    }
    Statement phone(m_db, "INSERT INTO phones (contact_id, position, raw, e164, min_match, type, pref) VALUES (?, ?, ?, ?, ?, ?, ?)");
    for (int i = 0; i < c.phones.size(); ++i) {
        const ParsedContact::Phone &p = c.phones.at(i);
        const QString e164 = phones().e164(p.raw);
        phone.reset();
        phone.bind(1, id).bind(2, i).bind(3, p.raw).bind(4, e164.isEmpty() ? QString() : e164);
        phone.bind(5, PhoneNumbers::minMatch(p.raw)).bind(6, p.type).bind(7, p.pref ? 1 : 0);
        if (!phone.run()) {
            return false;
        }
    }
    Statement email(m_db, "INSERT INTO emails (contact_id, position, address, address_folded, type, pref) VALUES (?, ?, ?, ?, ?, ?)");
    for (int i = 0; i < c.emails.size(); ++i) {
        const ParsedContact::Email &e = c.emails.at(i);
        email.reset();
        email.bind(1, id).bind(2, i).bind(3, e.address).bind(4, VCard::foldEmail(e.address)).bind(5, e.type).bind(6, e.pref ? 1 : 0);
        if (!email.run()) {
            return false;
        }
    }
    return true;
}

bool Store::removeOrphanPhotos()
{
    return m_db.exec("DELETE FROM photos WHERE hash NOT IN (SELECT photo_hash FROM contacts WHERE photo_hash IS NOT NULL)");
}

Store::Result Store::create(qint64 addressBook, const QByteArray &vcard)
{
    if (addressBook == 0) {
        addressBook = defaultAddressBook();
    }
    const AddressBookState book = addressBookState(addressBook);
    if (!book.exists) {
        return fail(Error::NotFound, QStringLiteral("no address book %1").arg(addressBook));
    }
    if (book.readOnly) {
        return fail(Error::ReadOnly, QStringLiteral("address book %1 is read-only").arg(addressBook));
    }
    std::optional<ParsedContact> c = VCard::parse(vcard);
    if (!c) {
        return fail(Error::Invalid, QStringLiteral("not a vCard with contact data"));
    }

    Transaction t(m_db);
    if (!t.isActive()) {
        return dbError();
    }
    if (uidTaken(m_db, addressBook, c->uid)) {
        c->uid = newUid();
        c->vcard = VCard::withUid(c->vcard, c->uid);
    }
    QString photo;
    const qint64 serial = nextSerial();
    if (serial < 0 || !storePhoto(*c, &photo)) {
        return dbError();
    }
    Statement q(m_db,
                "INSERT INTO contacts (addressbook_id, uid, vcard, display_name, sort_key, primary_phone, primary_email, photo_hash,"
                " dirty, serial, created, modified) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
    const qint64 time = now();
    q.bind(1, addressBook).bind(2, c->uid).bind(3, QString::fromUtf8(c->vcard)).bind(4, c->displayName).bind(5, c->sortKey);
    q.bind(6, c->primaryPhone()).bind(7, c->primaryEmail()).bind(8, photo).bind(9, book.local ? 0 : 1).bind(10, serial);
    q.bind(11, time).bind(12, time);
    if (!q.run()) {
        return dbError();
    }
    const qint64 id = m_db.lastInsertId();
    if (!writeIndex(id, *c) || !t.commit()) {
        return dbError();
    }
    Result r;
    r.id = id;
    r.changedContacts = true;
    return r;
}

Store::Result Store::update(qint64 id, const QByteArray &vcard, qint64 expectedSerial)
{
    const Row row = loadRow(m_db, id);
    if (!row.found || row.deleted) {
        return fail(Error::NotFound, QStringLiteral("no contact %1").arg(id));
    }
    if (expectedSerial != 0 && expectedSerial != row.serial) {
        return fail(Error::Conflict, QStringLiteral("contact %1 changed since serial %2").arg(id).arg(expectedSerial));
    }
    const AddressBookState book = addressBookState(row.addressBook);
    if (book.readOnly) {
        return fail(Error::ReadOnly, QStringLiteral("address book %1 is read-only").arg(row.addressBook));
    }
    std::optional<ParsedContact> c = VCard::parse(vcard);
    if (!c) {
        return fail(Error::Invalid, QStringLiteral("not a vCard with contact data"));
    }
    // The UID names the contact on the server; it never changes.
    if (c->uid != row.uid) {
        c->uid = row.uid;
        c->vcard = VCard::withUid(c->vcard, c->uid);
    }

    Transaction t(m_db);
    if (!t.isActive()) {
        return dbError();
    }
    QString photo;
    const qint64 serial = nextSerial();
    if (serial < 0 || !storePhoto(*c, &photo)) {
        return dbError();
    }
    // base_vcard keeps the server state, photo included, for the merge of a
    // later conflict.
    const bool keepBase = !book.local && !row.href.isEmpty() && !row.dirty;
    const QString base = keepBase ? QString::fromUtf8(fullVcard(row.vcard, row.photoHash)) : QString();
    Statement q(m_db,
                "UPDATE contacts SET vcard = ?, display_name = ?, sort_key = ?, primary_phone = ?, primary_email = ?, photo_hash = ?,"
                " dirty = ?, base_vcard = CASE WHEN ? THEN ? ELSE base_vcard END, serial = ?, modified = ? WHERE id = ?");
    q.bind(1, QString::fromUtf8(c->vcard)).bind(2, c->displayName).bind(3, c->sortKey).bind(4, c->primaryPhone());
    q.bind(5, c->primaryEmail()).bind(6, photo).bind(7, book.local ? 0 : 1).bind(8, keepBase ? 1 : 0).bind(9, base).bind(10, serial);
    q.bind(11, now()).bind(12, id);
    if (!q.run() || !writeIndex(id, *c) || !removeOrphanPhotos() || !t.commit()) {
        return dbError();
    }
    Result r;
    r.id = id;
    r.changedContacts = true;
    return r;
}

Store::Result Store::remove(qint64 id)
{
    const Row row = loadRow(m_db, id);
    if (!row.found || row.deleted) {
        return fail(Error::NotFound, QStringLiteral("no contact %1").arg(id));
    }
    const AddressBookState book = addressBookState(row.addressBook);
    if (book.readOnly) {
        return fail(Error::ReadOnly, QStringLiteral("address book %1 is read-only").arg(row.addressBook));
    }
    Transaction t(m_db);
    if (!t.isActive()) {
        return dbError();
    }
    const qint64 serial = nextSerial();
    // A contact on the server stays as tombstone until the deletion is uploaded.
    const bool upload = !book.local && !row.href.isEmpty();
    Statement q(m_db,
                "UPDATE contacts SET deleted = 1, dirty = ?, vcard = '', base_vcard = NULL, display_name = '', sort_key = '',"
                " primary_phone = NULL, primary_email = NULL, photo_hash = NULL, serial = ?, modified = ? WHERE id = ?");
    q.bind(1, upload ? 1 : 0).bind(2, serial).bind(3, now()).bind(4, id);
    Statement delPhones(m_db, "DELETE FROM phones WHERE contact_id = ?");
    Statement delEmails(m_db, "DELETE FROM emails WHERE contact_id = ?");
    delPhones.bind(1, id);
    delEmails.bind(1, id);
    if (serial < 0 || !q.run() || !delPhones.run() || !delEmails.run() || !removeOrphanPhotos() || !t.commit()) {
        return dbError();
    }
    Result r;
    r.id = id;
    r.changedContacts = true;
    return r;
}

Store::Result Store::setDefaultAddressBook(qint64 id)
{
    const AddressBookState book = addressBookState(id);
    if (!book.exists) {
        return fail(Error::NotFound, QStringLiteral("no address book %1").arg(id));
    }
    if (book.readOnly) {
        return fail(Error::ReadOnly, QStringLiteral("address book %1 is read-only").arg(id));
    }
    if (!setMeta(QStringLiteral("default_addressbook"), QString::number(id))) {
        return dbError();
    }
    Result r;
    r.changedAddressBooks = true;
    return r;
}

Store::Result Store::setAddressBookVisible(qint64 id, bool visible)
{
    Statement q(m_db, "UPDATE addressbooks SET visible = ? WHERE id = ?");
    q.bind(1, visible ? 1 : 0).bind(2, id);
    if (!q.run()) {
        return dbError();
    }
    if (m_db.changes() == 0) {
        return fail(Error::NotFound, QStringLiteral("no address book %1").arg(id));
    }
    Result r;
    r.changedAddressBooks = true;
    return r;
}

Store::Result Store::setAccountEnabled(qint64 id, bool enabled)
{
    Statement q(m_db, "UPDATE accounts SET enabled = ? WHERE id = ?");
    q.bind(1, enabled ? 1 : 0).bind(2, id);
    if (!q.run()) {
        return dbError();
    }
    if (m_db.changes() == 0) {
        return fail(Error::NotFound, QStringLiteral("no account %1").arg(id));
    }
    Result r;
    r.changedAddressBooks = true;
    return r;
}

Store::Result Store::setHomeRegion(const QString &region)
{
    static const QRegularExpression code(QStringLiteral("^[A-Za-z]{2}$"));
    if (!code.match(region).hasMatch()) {
        return fail(Error::Invalid, QStringLiteral("not an ISO 3166-1 alpha-2 code: %1").arg(region));
    }
    Transaction t(m_db);
    if (!t.isActive() || !setMeta(QStringLiteral("home_region"), region.toUpper())) {
        return dbError();
    }
    // Numbers without country code mean something else in the new region.
    Statement all(m_db, "SELECT rowid, raw FROM phones");
    Statement set(m_db, "UPDATE phones SET e164 = ? WHERE rowid = ?");
    Statement::Result s;
    while ((s = all.step()) == Statement::Row) {
        const QString e164 = phones().e164(all.text(1));
        set.reset();
        set.bind(1, e164.isEmpty() ? QString() : e164).bind(2, all.int64(0));
        if (!set.run()) {
            return dbError();
        }
    }
    if (s != Statement::Done || !t.commit()) {
        return dbError();
    }
    return Result();
}

Store::Result Store::addAccount(const QString &kind, const QString &koaId, const QString &name, const QString &icon)
{
    if (kind == QLatin1String("local") || kind.isEmpty()) {
        return fail(Error::Invalid, QStringLiteral("invalid account kind"));
    }
    Statement q(m_db, "INSERT INTO accounts (kind, koa_id, display_name, icon) VALUES (?, ?, ?, ?)");
    q.bind(1, kind).bind(2, koaId.isEmpty() ? QString() : koaId).bind(3, name).bind(4, icon);
    if (!q.run()) {
        return dbError();
    }
    Result r;
    r.id = m_db.lastInsertId();
    r.changedAddressBooks = true;
    return r;
}

Store::Result Store::addAddressBook(qint64 account, const QString &remoteUrl, const QString &name, bool readOnly)
{
    Statement q(m_db, "INSERT INTO addressbooks (account_id, remote_url, display_name, read_only) VALUES (?, ?, ?, ?)");
    q.bind(1, account).bind(2, remoteUrl).bind(3, name).bind(4, readOnly ? 1 : 0);
    if (!q.run()) {
        return dbError();
    }
    Result r;
    r.id = m_db.lastInsertId();
    r.changedAddressBooks = true;
    return r;
}

Store::Result Store::removeAddressBook(qint64 id)
{
    if (id == LocalAddressBookId) {
        return fail(Error::Invalid, QStringLiteral("the local address book cannot be removed"));
    }
    if (!addressBookState(id).exists) {
        return fail(Error::NotFound, QStringLiteral("no address book %1").arg(id));
    }
    Transaction t(m_db);
    if (!t.isActive()) {
        return dbError();
    }
    const qint64 serial = nextSerial();
    // Readers see the contacts go as tombstones; nothing is uploaded.
    Statement tomb(m_db,
                   "UPDATE contacts SET deleted = 1, dirty = 0, vcard = '', base_vcard = NULL, display_name = '', sort_key = '',"
                   " primary_phone = NULL, primary_email = NULL, photo_hash = NULL, serial = ?, modified = ?"
                   " WHERE addressbook_id = ? AND (deleted = 0 OR dirty = 1)");
    tomb.bind(1, serial).bind(2, now()).bind(3, id);
    Statement phonesDel(m_db, "DELETE FROM phones WHERE contact_id IN (SELECT id FROM contacts WHERE addressbook_id = ?)");
    Statement emailsDel(m_db, "DELETE FROM emails WHERE contact_id IN (SELECT id FROM contacts WHERE addressbook_id = ?)");
    phonesDel.bind(1, id);
    emailsDel.bind(1, id);
    Statement book(m_db, "DELETE FROM addressbooks WHERE id = ?");
    book.bind(1, id);
    if (serial < 0 || !tomb.run() || !phonesDel.run() || !emailsDel.run() || !book.run() || !removeOrphanPhotos()) {
        return dbError();
    }
    if (defaultAddressBook() == id && !setMeta(QStringLiteral("default_addressbook"), QString::number(LocalAddressBookId))) {
        return dbError();
    }
    if (!t.commit()) {
        return dbError();
    }
    Result r;
    r.changedContacts = true;
    r.changedAddressBooks = true;
    return r;
}

Store::Result Store::removeAccount(qint64 id)
{
    if (id == LocalAccountId) {
        return fail(Error::Invalid, QStringLiteral("the local account cannot be removed"));
    }
    QList<qint64> books;
    {
        Statement q(m_db, "SELECT id FROM addressbooks WHERE account_id = ?");
        q.bind(1, id);
        while (q.step() == Statement::Row) {
            books.append(q.int64(0));
        }
    }
    Result r;
    for (const qint64 book : std::as_const(books)) {
        r = removeAddressBook(book);
        if (!r.ok()) {
            return r;
        }
    }
    Statement q(m_db, "DELETE FROM accounts WHERE id = ?");
    q.bind(1, id);
    if (!q.run()) {
        return dbError();
    }
    if (m_db.changes() == 0) {
        return fail(Error::NotFound, QStringLiteral("no account %1").arg(id));
    }
    r.changedAddressBooks = true;
    return r;
}

bool Store::hasSyncAccounts()
{
    Statement q(m_db, "SELECT 1 FROM accounts WHERE kind != 'local' AND enabled = 1");
    return q.step() == Statement::Row;
}

QByteArray Store::fullVcard(const QString &vcard, const QString &photoHash)
{
    if (photoHash.isEmpty()) {
        return vcard.toUtf8();
    }
    Statement q(m_db, "SELECT data, mime FROM photos WHERE hash = ?");
    q.bind(1, photoHash);
    if (q.step() != Statement::Row) {
        return vcard.toUtf8();
    }
    return VCard::withPhoto(vcard.toUtf8(), q.blob(0), q.text(1));
}

QList<Store::Pending> Store::pendingUploads(qint64 addressBook)
{
    QList<Pending> out;
    Statement q(m_db,
                "SELECT c.id, c.href, c.etag, c.vcard, c.deleted, c.serial, p.data, p.mime, c.uid FROM contacts c"
                " LEFT JOIN photos p ON p.hash = c.photo_hash WHERE c.addressbook_id = ? AND c.dirty = 1 ORDER BY c.serial");
    q.bind(1, addressBook);
    while (q.step() == Statement::Row) {
        Pending p;
        p.id = q.int64(0);
        p.href = q.text(1);
        p.etag = q.text(2);
        p.deleted = q.int64(4) != 0;
        p.serial = q.int64(5);
        p.uid = q.text(8);
        if (!p.deleted) {
            p.vcard = q.isNull(6) ? q.text(3).toUtf8() : VCard::withPhoto(q.text(3).toUtf8(), q.blob(6), q.text(7));
        }
        out.append(p);
    }
    return out;
}

QHash<QString, QString> Store::remoteEtags(qint64 addressBook)
{
    QHash<QString, QString> out;
    Statement q(m_db, "SELECT href, etag FROM contacts WHERE addressbook_id = ? AND href IS NOT NULL AND (deleted = 0 OR dirty = 1)");
    q.bind(1, addressBook);
    while (q.step() == Statement::Row) {
        out.insert(q.text(0), q.text(1));
    }
    return out;
}

bool Store::hasPendingUploads(qint64 addressBook)
{
    Statement q(m_db, "SELECT 1 FROM contacts WHERE addressbook_id = ? AND dirty = 1");
    q.bind(1, addressBook);
    return q.step() == Statement::Row;
}

bool Store::writeServerState(qint64 id, qint64 addressBook, const QString &href, const QString &etag, const ParsedContact &c, qint64 serial)
{
    QString photo;
    if (!storePhoto(c, &photo)) {
        return false;
    }
    const qint64 time = now();
    if (id) {
        Statement q(m_db,
                    "UPDATE contacts SET uid = ?, href = ?, etag = ?, vcard = ?, base_vcard = NULL, display_name = ?, sort_key = ?,"
                    " primary_phone = ?, primary_email = ?, photo_hash = ?, dirty = 0, deleted = 0, serial = ?, modified = ? WHERE id = ?");
        q.bind(1, c.uid).bind(2, href).bind(3, etag).bind(4, QString::fromUtf8(c.vcard)).bind(5, c.displayName).bind(6, c.sortKey);
        q.bind(7, c.primaryPhone()).bind(8, c.primaryEmail()).bind(9, photo).bind(10, serial).bind(11, time).bind(12, id);
        if (!q.run()) {
            return false;
        }
    } else {
        Statement q(m_db,
                    "INSERT INTO contacts (addressbook_id, uid, href, etag, vcard, display_name, sort_key, primary_phone, primary_email,"
                    " photo_hash, dirty, serial, created, modified) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 0, ?, ?, ?)");
        q.bind(1, addressBook).bind(2, c.uid).bind(3, href).bind(4, etag).bind(5, QString::fromUtf8(c.vcard)).bind(6, c.displayName);
        q.bind(7, c.sortKey).bind(8, c.primaryPhone()).bind(9, c.primaryEmail()).bind(10, photo).bind(11, serial).bind(12, time);
        q.bind(13, time);
        if (!q.run()) {
            return false;
        }
        id = m_db.lastInsertId();
    }
    return writeIndex(id, c);
}

Store::Result Store::applyRemoteItem(qint64 addressBook, const RemoteItem &item, RemoteMode mode, QList<Note> *notes)
{
    std::optional<ParsedContact> c = VCard::parse(item.vcard);
    if (!c) {
        return fail(Error::Invalid, QStringLiteral("not a vCard with contact data: %1").arg(item.href));
    }
    struct Local {
        qint64 id = 0;
        QString etag;
        bool dirty = false;
        QString vcard;
        QString base;
        QString photoHash;
        QString name;
        bool linked = true; // false: created here, not uploaded yet
    } local;
    {
        Statement q(m_db,
                    "SELECT id, etag, dirty, vcard, base_vcard, photo_hash, display_name FROM contacts"
                    " WHERE addressbook_id = ? AND href = ? AND deleted = 0");
        q.bind(1, addressBook).bind(2, item.href);
        if (q.step() == Statement::Row) {
            local = {q.int64(0), q.text(1), q.int64(2) != 0, q.text(3), q.text(4), q.text(5), q.text(6), true};
        }
    }
    if (!local.id) {
        Statement q(m_db,
                    "SELECT id, href, dirty, vcard, photo_hash, display_name FROM contacts WHERE addressbook_id = ? AND uid = ? AND deleted = 0");
        q.bind(1, addressBook).bind(2, c->uid);
        if (q.step() == Statement::Row) {
            if (!q.text(1).isEmpty() || mode == RemoteMode::Strict) {
                return fail(Error::Conflict, QStringLiteral("UID %1 of %2 is used by another contact").arg(c->uid, item.href));
            }
            local = {q.int64(0), QString(), q.int64(2) != 0, q.text(3), QString(), q.text(4), q.text(5), false};
        }
    }
    Result r;
    r.id = local.id;
    if (local.id && local.linked && !item.etag.isEmpty() && local.etag == item.etag) {
        return r;
    }
    if (local.dirty && mode == RemoteMode::Strict) {
        return fail(Error::Conflict, QStringLiteral("contact %1 has local changes").arg(local.id));
    }
    if (!local.id) {
        Statement tomb(m_db, "SELECT etag FROM contacts WHERE addressbook_id = ? AND href = ? AND deleted = 1 AND dirty = 1");
        tomb.bind(1, addressBook).bind(2, item.href);
        if (tomb.step() == Statement::Row && !item.etag.isEmpty() && tomb.text(0) == item.etag) {
            // Unchanged on the server: the local deletion still goes out.
            return r;
        }
    }
    const qint64 serial = nextSerial();
    if (serial < 0) {
        return dbError();
    }
    r.changedContacts = true;

    if (!local.id) {
        // A local deletion not yet uploaded loses against the server's change:
        // the tombstone no longer goes out, the contact comes back under its
        // old id.
        qint64 restored = 0;
        {
            Statement tomb(m_db, "SELECT id FROM contacts WHERE addressbook_id = ? AND href = ? AND deleted = 1 AND dirty = 1");
            tomb.bind(1, addressBook).bind(2, item.href);
            if (tomb.step() == Statement::Row) {
                restored = tomb.int64(0);
            }
        }
        Statement drop(m_db, "UPDATE contacts SET dirty = 0, href = NULL WHERE addressbook_id = ? AND href = ? AND deleted = 1 AND id != ?");
        drop.bind(1, addressBook).bind(2, item.href).bind(3, restored);
        if (!drop.run() || !writeServerState(restored, addressBook, item.href, item.etag, *c, serial) || !removeOrphanPhotos()) {
            return dbError();
        }
        r.id = restored ? restored : m_db.lastInsertId();
        if (restored && notes) {
            notes->append({r.id, c->displayName, QStringLiteral("deleted here, changed on the server: restored")});
        }
        return r;
    }
    if (!local.dirty) {
        if (!writeServerState(local.id, addressBook, item.href, item.etag, *c, serial) || !removeOrphanPhotos()) {
            return dbError();
        }
        return r;
    }

    // Changed on both sides.
    const QByteArray mine = fullVcard(local.vcard, local.photoHash);
    const VCard::MergeResult merged = VCard::merge(local.base.toUtf8(), mine, item.vcard);
    if (!merged.conflicts.isEmpty() && notes) {
        notes->append({local.id, local.name, merged.conflicts.join(QStringLiteral("; "))});
    }
    if (merged.sameAsServer) {
        if (!writeServerState(local.id, addressBook, item.href, item.etag, *c, serial) || !removeOrphanPhotos()) {
            return dbError();
        }
        return r;
    }
    std::optional<ParsedContact> m = VCard::parse(merged.vcard);
    if (!m) {
        return fail(Error::Invalid, QStringLiteral("merge of contact %1 gave no vCard").arg(local.id));
    }
    QString photo;
    if (!storePhoto(*m, &photo)) {
        return dbError();
    }
    Statement q(m_db,
                "UPDATE contacts SET uid = ?, href = ?, etag = ?, vcard = ?, base_vcard = ?, display_name = ?, sort_key = ?, primary_phone = ?,"
                " primary_email = ?, photo_hash = ?, dirty = 1, serial = ?, modified = ? WHERE id = ?");
    q.bind(1, m->uid).bind(2, item.href).bind(3, item.etag).bind(4, QString::fromUtf8(m->vcard)).bind(5, QString::fromUtf8(item.vcard));
    q.bind(6, m->displayName).bind(7, m->sortKey).bind(8, m->primaryPhone()).bind(9, m->primaryEmail()).bind(10, photo).bind(11, serial);
    q.bind(12, now()).bind(13, local.id);
    if (!q.run() || !writeIndex(local.id, *m) || !removeOrphanPhotos()) {
        return dbError();
    }
    return r;
}

Store::Result Store::applyRemoteDeletionItem(qint64 addressBook, const QString &href, bool *changed)
{
    // Deleted on both sides: the tombstone needs no upload any more.
    Statement both(m_db, "UPDATE contacts SET dirty = 0, href = NULL WHERE addressbook_id = ? AND href = ? AND deleted = 1");
    both.bind(1, addressBook).bind(2, href);
    if (!both.run()) {
        return dbError();
    }
    Result r;
    Statement q(m_db, "SELECT id, dirty FROM contacts WHERE addressbook_id = ? AND href = ? AND deleted = 0");
    q.bind(1, addressBook).bind(2, href);
    if (q.step() != Statement::Row) {
        return r;
    }
    const qint64 id = q.int64(0);
    r.id = id;
    if (q.int64(1) != 0) {
        // Changed here, deleted there: the local copy wins and is created anew.
        Statement keep(m_db, "UPDATE contacts SET href = NULL, etag = NULL, base_vcard = NULL WHERE id = ?");
        keep.bind(1, id);
        return keep.run() ? r : dbError();
    }
    const qint64 serial = nextSerial();
    Statement tomb(m_db,
                   "UPDATE contacts SET deleted = 1, dirty = 0, href = NULL, vcard = '', base_vcard = NULL, display_name = '',"
                   " sort_key = '', primary_phone = NULL, primary_email = NULL, photo_hash = NULL, serial = ?, modified = ?"
                   " WHERE id = ?");
    tomb.bind(1, serial).bind(2, now()).bind(3, id);
    Statement delPhones(m_db, "DELETE FROM phones WHERE contact_id = ?");
    Statement delEmails(m_db, "DELETE FROM emails WHERE contact_id = ?");
    delPhones.bind(1, id);
    delEmails.bind(1, id);
    if (serial < 0 || !tomb.run() || !delPhones.run() || !delEmails.run() || !removeOrphanPhotos()) {
        return dbError();
    }
    *changed = true;
    r.changedContacts = true;
    return r;
}

Store::Result Store::applyRemoteBatch(qint64 addressBook, const QList<RemoteItem> &items, const QStringList &deletions, QList<Note> *notes)
{
    Transaction t(m_db);
    if (!t.isActive()) {
        return dbError();
    }
    Result total;
    for (const RemoteItem &item : items) {
        const Result r = applyRemoteItem(addressBook, item, RemoteMode::Merge, notes);
        if (r.error == Error::DiskFull || r.error == Error::Failed) {
            return r;
        }
        if (!r.ok()) {
            // One broken or clashing card must not stop the address book.
            if (notes) {
                notes->append({0, item.href, QStringLiteral("not taken over: ") + r.message});
            }
            continue;
        }
        total.changedContacts |= r.changedContacts;
    }
    for (const QString &href : deletions) {
        bool changed = false;
        const Result r = applyRemoteDeletionItem(addressBook, href, &changed);
        if (!r.ok()) {
            return r;
        }
        total.changedContacts |= changed;
    }
    if (!t.commit()) {
        return dbError();
    }
    return total;
}

Store::Result Store::applyRemote(qint64 addressBook, const QString &href, const QString &etag, const QByteArray &vcard)
{
    Transaction t(m_db);
    if (!t.isActive()) {
        return dbError();
    }
    const Result r = applyRemoteItem(addressBook, {href, etag, vcard}, RemoteMode::Strict, nullptr);
    if (!r.ok() || !r.changedContacts) {
        return r;
    }
    return t.commit() ? r : dbError();
}

Store::Result Store::applyRemoteDeletion(qint64 addressBook, const QString &href)
{
    Transaction t(m_db);
    if (!t.isActive()) {
        return dbError();
    }
    bool changed = false;
    const Result r = applyRemoteDeletionItem(addressBook, href, &changed);
    if (!r.ok()) {
        return r;
    }
    return t.commit() ? r : dbError();
}

Store::Result Store::unlinkRemote(qint64 id)
{
    Statement q(m_db, "UPDATE contacts SET href = NULL, etag = NULL, base_vcard = NULL WHERE id = ? AND deleted = 0");
    q.bind(1, id);
    if (!q.run()) {
        return dbError();
    }
    Result r;
    r.id = id;
    return r;
}

Store::Result Store::markUploaded(qint64 id, qint64 serial, const QString &href, const QString &etag)
{
    const Row row = loadRow(m_db, id);
    if (!row.found) {
        return fail(Error::NotFound, QStringLiteral("no contact %1").arg(id));
    }
    const bool current = row.serial == serial;
    Statement q(m_db,
                row.deleted ? "UPDATE contacts SET dirty = CASE WHEN ? THEN 0 ELSE dirty END, href = NULL, etag = NULL WHERE id = ?"
                            : "UPDATE contacts SET dirty = CASE WHEN ? THEN 0 ELSE dirty END,"
                              " base_vcard = CASE WHEN ? THEN NULL ELSE base_vcard END, href = ?, etag = ? WHERE id = ?");
    if (row.deleted) {
        q.bind(1, current ? 1 : 0).bind(2, id);
    } else {
        // A contact changed during the upload stays dirty with its old base.
        q.bind(1, current ? 1 : 0).bind(2, current ? 1 : 0).bind(3, href).bind(4, etag).bind(5, id);
    }
    if (!q.run()) {
        return dbError();
    }
    Result r;
    r.id = id;
    return r;
}

Store::Result Store::importContacts(qint64 addressBook, const QList<ImportItem> &items, QHash<QString, qint64> *ids)
{
    const AddressBookState book = addressBookState(addressBook);
    if (!book.exists) {
        return fail(Error::NotFound, QStringLiteral("no address book %1").arg(addressBook));
    }
    Transaction t(m_db);
    if (!t.isActive()) {
        return dbError();
    }
    qint64 serial = 0;
    qint64 imported = 0;
    const qint64 time = now();
    Statement insert(m_db,
                     "INSERT INTO contacts (addressbook_id, uid, vcard, display_name, sort_key, primary_phone, primary_email, photo_hash,"
                     " dirty, serial, created, modified, import_source) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
    for (const ImportItem &item : items) {
        const qint64 known = idForImportSource(item.source);
        if (known) {
            ids->insert(item.source, known);
            continue;
        }
        std::optional<ParsedContact> c = VCard::parse(item.vcard);
        if (!c) {
            continue;
        }
        if (uidTaken(m_db, addressBook, c->uid)) {
            c->uid = newUid();
            c->vcard = VCard::withUid(c->vcard, c->uid);
        }
        if (serial == 0) {
            serial = nextSerial();
        }
        QString photo;
        if (serial < 0 || !storePhoto(*c, &photo)) {
            return dbError();
        }
        insert.reset();
        insert.bind(1, addressBook).bind(2, c->uid).bind(3, QString::fromUtf8(c->vcard)).bind(4, c->displayName).bind(5, c->sortKey);
        insert.bind(6, c->primaryPhone()).bind(7, c->primaryEmail()).bind(8, photo).bind(9, book.local ? 0 : 1).bind(10, serial);
        insert.bind(11, time).bind(12, time).bind(13, item.source);
        if (!insert.run()) {
            return dbError();
        }
        const qint64 id = m_db.lastInsertId();
        if (!writeIndex(id, *c)) {
            return dbError();
        }
        ids->insert(item.source, id);
        ++imported;
    }
    if (!t.commit()) {
        return dbError();
    }
    Result r;
    r.id = imported;
    r.changedContacts = imported > 0;
    return r;
}

qint64 Store::idForImportSource(const QString &source)
{
    Statement q(m_db, "SELECT id FROM contacts WHERE import_source = ?");
    q.bind(1, source);
    return q.step() == Statement::Row ? q.int64(0) : 0;
}

QList<Store::Account> Store::accounts()
{
    QList<Account> out;
    Statement q(m_db,
                "SELECT id, kind, koa_id, display_name, icon, enabled, sync_interval, last_sync, sync_state, last_error, sync_note,"
                " sync_note_time FROM accounts ORDER BY id");
    while (q.step() == Statement::Row) {
        Account a;
        a.id = q.int64(0);
        a.kind = q.text(1);
        a.koaId = q.text(2);
        a.name = q.text(3);
        a.icon = q.text(4);
        a.enabled = q.int64(5) != 0;
        a.syncInterval = q.int64(6);
        a.lastSync = q.int64(7);
        a.syncState = int(q.int64(8));
        a.lastError = q.text(9);
        a.note = q.text(10);
        a.noteTime = q.int64(11);
        out.append(a);
    }
    return out;
}

Store::Account Store::account(qint64 id)
{
    const QList<Account> all = accounts();
    for (const Account &a : all) {
        if (a.id == id) {
            return a;
        }
    }
    return Account{};
}

qint64 Store::accountForKoaId(const QString &koaId)
{
    Statement q(m_db, "SELECT id FROM accounts WHERE koa_id = ?");
    q.bind(1, koaId);
    return q.step() == Statement::Row ? q.int64(0) : 0;
}

qint64 Store::accountOfAddressBook(qint64 addressBook)
{
    Statement q(m_db, "SELECT account_id FROM addressbooks WHERE id = ?");
    q.bind(1, addressBook);
    return q.step() == Statement::Row ? q.int64(0) : 0;
}

qint64 Store::accountOfContact(qint64 contact)
{
    Statement q(m_db, "SELECT b.account_id FROM contacts c JOIN addressbooks b ON b.id = c.addressbook_id WHERE c.id = ?");
    q.bind(1, contact);
    return q.step() == Statement::Row ? q.int64(0) : 0;
}

Store::Result Store::setAccountName(qint64 id, const QString &name)
{
    Statement q(m_db, "UPDATE accounts SET display_name = ? WHERE id = ? AND display_name != ?");
    q.bind(1, name).bind(2, id).bind(3, name);
    if (!q.run()) {
        return dbError();
    }
    Result r;
    r.changedAddressBooks = m_db.changes() > 0;
    return r;
}

Store::Result Store::setSyncOutcome(qint64 account, int state, const QString &message, qint64 time)
{
    Statement q(m_db,
                state == 0 ? "UPDATE accounts SET sync_state = 0, last_sync = ?, last_error = NULL, last_error_time = NULL WHERE id = ?"
                           : "UPDATE accounts SET sync_state = ?, last_error = ?, last_error_time = ? WHERE id = ?");
    if (state == 0) {
        q.bind(1, time).bind(2, account);
    } else {
        q.bind(1, state).bind(2, message).bind(3, time).bind(4, account);
    }
    return q.run() ? Result() : dbError();
}

Store::Result Store::setSyncNote(qint64 account, const QString &note, qint64 time)
{
    Statement q(m_db, "UPDATE accounts SET sync_note = ?, sync_note_time = ? WHERE id = ?");
    q.bind(1, note).bind(2, time).bind(3, account);
    return q.run() ? Result() : dbError();
}

QList<Store::AddressBook> Store::addressBooks(qint64 account)
{
    QList<AddressBook> out;
    Statement q(m_db,
                "SELECT b.id, b.account_id, b.remote_url, b.display_name, b.read_only, b.visible, b.sync_token,"
                " (SELECT count(*) FROM contacts c WHERE c.addressbook_id = b.id AND c.deleted = 0)"
                " FROM addressbooks b WHERE ? = 0 OR b.account_id = ? ORDER BY b.id");
    q.bind(1, account).bind(2, account);
    while (q.step() == Statement::Row) {
        AddressBook b;
        b.id = q.int64(0);
        b.account = q.int64(1);
        b.remoteUrl = q.text(2);
        b.name = q.text(3);
        b.readOnly = q.int64(4) != 0;
        b.visible = q.int64(5) != 0;
        b.syncToken = q.text(6);
        b.contacts = q.int64(7);
        out.append(b);
    }
    return out;
}

Store::Result Store::updateAddressBook(qint64 id, const QString &name, bool readOnly)
{
    Statement q(m_db, "UPDATE addressbooks SET display_name = ?, read_only = ? WHERE id = ? AND (display_name != ? OR read_only != ?)");
    q.bind(1, name).bind(2, readOnly ? 1 : 0).bind(3, id).bind(4, name).bind(5, readOnly ? 1 : 0);
    if (!q.run()) {
        return dbError();
    }
    Result r;
    r.changedAddressBooks = m_db.changes() > 0;
    // New contacts must not go to an address book that takes none.
    if (readOnly && defaultAddressBook() == id) {
        if (!setMeta(QStringLiteral("default_addressbook"), QString::number(LocalAddressBookId))) {
            return dbError();
        }
        r.changedAddressBooks = true;
    }
    return r;
}

Store::Result Store::settleReadOnly(qint64 addressBook, QList<Note> *notes)
{
    Transaction t(m_db);
    if (!t.isActive()) {
        return dbError();
    }
    struct Row {
        qint64 id;
        QString name;
        QString href;
        QString uid;
        QString vcard;
        bool deleted;
    };
    QList<Row> rows;
    {
        Statement q(m_db, "SELECT id, display_name, href, uid, vcard, deleted FROM contacts WHERE addressbook_id = ? AND dirty = 1");
        q.bind(1, addressBook);
        while (q.step() == Statement::Row) {
            rows.append({q.int64(0), q.text(1), q.text(2), q.text(3), q.text(4), q.int64(5) != 0});
        }
    }
    Result r;
    if (rows.isEmpty()) {
        return r;
    }
    const qint64 serial = nextSerial();
    if (serial < 0) {
        return dbError();
    }
    bool refetch = false;
    for (const Row &row : std::as_const(rows)) {
        if (row.href.isEmpty() && row.deleted) {
            // Created and deleted here: nothing left to do.
            Statement q(m_db, "UPDATE contacts SET dirty = 0 WHERE id = ?");
            q.bind(1, row.id);
            if (!q.run()) {
                return dbError();
            }
            continue;
        }
        if (row.href.isEmpty()) {
            // Created here and never on the server: it stays on the phone.
            QString uid = row.uid;
            QString vcard = row.vcard;
            if (uidTaken(m_db, LocalAddressBookId, uid, row.id)) {
                uid = newUid();
                vcard = QString::fromUtf8(VCard::withUid(vcard.toUtf8(), uid));
            }
            Statement q(m_db,
                        "UPDATE contacts SET addressbook_id = ?, uid = ?, vcard = ?, dirty = 0, etag = NULL, base_vcard = NULL,"
                        " serial = ?, modified = ? WHERE id = ?");
            q.bind(1, LocalAddressBookId).bind(2, uid).bind(3, vcard).bind(4, serial).bind(5, now()).bind(6, row.id);
            if (!q.run()) {
                return dbError();
            }
            if (notes) {
                notes->append({row.id, row.name, QStringLiteral("the address book is read-only on the server: moved to the phone")});
            }
            continue;
        }
        // A server contact changed or deleted here: the server keeps its
        // version, which the next fetch brings back (a deletion as for a
        // contact deleted here and changed on the server: under its id).
        Statement q(m_db, row.deleted ? "UPDATE contacts SET etag = '' WHERE id = ?" : "UPDATE contacts SET dirty = 0, etag = '' WHERE id = ?");
        q.bind(1, row.id);
        if (!q.run()) {
            return dbError();
        }
        if (notes) {
            notes->append({row.id,
                           row.name,
                           row.deleted ? QStringLiteral("the address book is read-only on the server: deletion not possible")
                                       : QStringLiteral("the address book is read-only on the server: local change dropped, local: %1").arg(row.vcard)});
        }
        refetch = true;
    }
    if (refetch) {
        Statement q(m_db, "UPDATE addressbooks SET sync_token = NULL WHERE id = ?");
        q.bind(1, addressBook);
        if (!q.run()) {
            return dbError();
        }
    }
    if (!t.commit()) {
        return dbError();
    }
    r.changedContacts = true;
    return r;
}

Store::Result Store::setSyncToken(qint64 addressBook, const QString &syncToken, qint64 time)
{
    Statement q(m_db, "UPDATE addressbooks SET sync_token = ?, last_sync = ? WHERE id = ?");
    q.bind(1, syncToken.isEmpty() ? QString() : syncToken).bind(2, time).bind(3, addressBook);
    return q.run() ? Result() : dbError();
}

bool Store::hasFreeSpace(qint64 reserve) const
{
    struct statvfs fs;
    if (statvfs(QFile::encodeName(QFileInfo(m_path).absolutePath()).constData(), &fs) != 0) {
        return true;
    }
    return qint64(fs.f_bavail) * qint64(fs.f_frsize) > reserve;
}

void Store::purgeTombstones(qint64 time)
{
    Transaction t(m_db);
    if (!t.isActive()) {
        return;
    }
    Statement newest(m_db, "SELECT max(serial) FROM contacts WHERE deleted = 1 AND dirty = 0 AND modified < ?");
    newest.bind(1, time - TombstoneLifetime);
    if (newest.step() != Statement::Row || newest.isNull(0)) {
        return;
    }
    const qint64 purgedUpTo = newest.int64(0);
    Statement del(m_db, "DELETE FROM contacts WHERE deleted = 1 AND dirty = 0 AND serial <= ?");
    del.bind(1, purgedUpTo);
    Statement min(m_db, "UPDATE meta SET value = max(value, ?) WHERE key = 'min_serial'");
    min.bind(1, purgedUpTo);
    if (del.run() && min.run()) {
        t.commit();
    }
}

void Store::checkpoint()
{
    m_db.exec("PRAGMA wal_checkpoint(TRUNCATE)");
}

}
