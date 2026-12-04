// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "reader.h"
#include "schema.h"
#include "vcard.h"

#include <QFileInfo>
#include <QSet>

namespace ContactStore
{

// Only contacts of visible address books of enabled accounts.
#define VISIBLE " JOIN addressbooks b ON b.id = c.addressbook_id JOIN accounts a ON a.id = b.account_id"
#define VISIBLE_WHERE " AND b.visible = 1 AND a.enabled = 1"

namespace
{
const char contactColumns[] = "c.id, c.addressbook_id, c.serial, c.deleted, c.display_name, c.primary_phone, c.primary_email, c.photo_hash, c.sort_key";

ContactRow rowFrom(const Statement &q)
{
    ContactRow r;
    r.id = q.int64(0);
    r.addressBookId = q.int64(1);
    r.serial = q.int64(2);
    r.deleted = q.int64(3) != 0;
    r.displayName = q.text(4);
    r.primaryPhone = q.text(5);
    r.primaryEmail = q.text(6);
    r.photoHash = q.text(7);
    r.sortKey = q.text(8);
    return r;
}

qint64 metaInt(Database &db, const char *key)
{
    Statement q(db, "SELECT value FROM meta WHERE key = ?");
    q.bind(1, QString::fromLatin1(key));
    return q.step() == Statement::Row ? q.int64(0) : 0;
}
}

Reader::State Reader::open(const QString &path)
{
    m_db.close();
    if (!QFileInfo::exists(path)) {
        return m_state = State::Missing;
    }
    if (!m_db.open(path, Database::Mode::Read) || !Schema::configureReader(m_db)) {
        m_db.close();
        return m_state = State::Failed;
    }
    const int version = Schema::version(m_db);
    if (version == 0) {
        // Created but not yet initialised by the service.
        m_db.close();
        return m_state = State::Missing;
    }
    if (version != SchemaVersion) {
        m_db.close();
        return m_state = State::SchemaMismatch;
    }
    return m_state = State::Open;
}

bool Reader::loadAll(QList<ContactRow> *rows, qint64 *serial)
{
    if (!isOpen()) {
        return false;
    }
    Transaction t(m_db, false);
    *serial = metaInt(m_db, "serial");
    const QByteArray sql = QByteArray("SELECT ") + contactColumns
        + " FROM contacts c JOIN addressbooks b ON b.id = c.addressbook_id JOIN accounts a ON a.id = b.account_id"
          " WHERE c.deleted = 0 AND b.visible = 1 AND a.enabled = 1";
    Statement q(m_db, sql.constData());
    rows->clear();
    Statement::Result r;
    while ((r = q.step()) == Statement::Row) {
        rows->append(rowFrom(q));
    }
    t.rollback();
    return r == Statement::Done;
}

bool Reader::contact(qint64 id, ContactRow *row)
{
    if (!isOpen()) {
        return false;
    }
    const QByteArray sql = QByteArray("SELECT ") + contactColumns + " FROM contacts c WHERE c.id = ?";
    Statement q(m_db, sql.constData());
    q.bind(1, id);
    if (q.step() != Statement::Row) {
        return false;
    }
    *row = rowFrom(q);
    return true;
}

bool Reader::changedSince(qint64 serial, QList<ContactRow> *rows, qint64 *newSerial)
{
    if (!isOpen()) {
        return false;
    }
    Transaction t(m_db, false);
    if (metaInt(m_db, "min_serial") > serial) {
        return false;
    }
    *newSerial = metaInt(m_db, "serial");
    const QByteArray sql = QByteArray("SELECT ") + contactColumns + " FROM contacts c WHERE c.serial > ? ORDER BY c.serial";
    Statement q(m_db, sql.constData());
    q.bind(1, serial);
    rows->clear();
    Statement::Result r;
    while ((r = q.step()) == Statement::Row) {
        rows->append(rowFrom(q));
    }
    return r == Statement::Done;
}

qint64 Reader::currentSerial()
{
    return isOpen() ? metaInt(m_db, "serial") : 0;
}

bool Reader::addressBooks(QHash<qint64, AddressBookInfo> *books)
{
    if (!isOpen()) {
        return false;
    }
    QHash<qint64, AddressBookInfo> out;
    Statement q(m_db,
                "SELECT b.id, b.account_id, b.display_name, a.kind, a.display_name, a.icon, b.read_only, b.visible AND a.enabled"
                " FROM addressbooks b JOIN accounts a ON a.id = b.account_id");
    Statement::Result r;
    while ((r = q.step()) == Statement::Row) {
        AddressBookInfo b;
        b.id = q.int64(0);
        b.accountId = q.int64(1);
        b.name = q.text(2);
        b.accountKind = q.text(3);
        b.accountName = q.text(4);
        b.accountIcon = q.text(5);
        b.readOnly = q.int64(6) != 0;
        b.visible = q.int64(7) != 0;
        out.insert(b.id, b);
    }
    if (r != Statement::Done) {
        return false;
    }
    *books = out;
    return true;
}

qint64 Reader::defaultAddressBook()
{
    return isOpen() ? metaInt(m_db, "default_addressbook") : LocalAddressBookId;
}

QByteArray Reader::vcard(qint64 id)
{
    if (!isOpen()) {
        return QByteArray();
    }
    Statement q(m_db, "SELECT c.vcard, p.data, p.mime FROM contacts c LEFT JOIN photos p ON p.hash = c.photo_hash WHERE c.id = ? AND c.deleted = 0");
    q.bind(1, id);
    if (q.step() != Statement::Row) {
        return QByteArray();
    }
    const QByteArray text = q.text(0).toUtf8();
    if (q.isNull(1)) {
        return text;
    }
    return VCard::withPhoto(text, q.blob(1), q.text(2));
}

QStringList Reader::phoneNumbers(qint64 id)
{
    QStringList out;
    if (!isOpen()) {
        return out;
    }
    Statement q(m_db, "SELECT raw FROM phones WHERE contact_id = ? ORDER BY position");
    q.bind(1, id);
    while (q.step() == Statement::Row) {
        out.append(q.text(0));
    }
    return out;
}

QStringList Reader::emails(qint64 id)
{
    QStringList out;
    if (!isOpen()) {
        return out;
    }
    Statement q(m_db, "SELECT address FROM emails WHERE contact_id = ? ORDER BY position");
    q.bind(1, id);
    while (q.step() == Statement::Row) {
        out.append(q.text(0));
    }
    return out;
}

QByteArray Reader::thumbnail(const QString &hash)
{
    if (!isOpen() || hash.isEmpty()) {
        return QByteArray();
    }
    Statement q(m_db, "SELECT coalesce(thumb, data) FROM photos WHERE hash = ?");
    q.bind(1, hash);
    return q.step() == Statement::Row ? q.blob(0) : QByteArray();
}

QString Reader::homeRegion()
{
    if (!isOpen()) {
        return PhoneNumbers::systemRegion();
    }
    Statement q(m_db, "SELECT value FROM meta WHERE key = 'home_region'");
    const QString region = q.step() == Statement::Row ? q.text(0) : QString();
    return region.isEmpty() ? PhoneNumbers::systemRegion() : region;
}

QList<qint64> Reader::findByPhone(const QString &number)
{
    QList<qint64> ids;
    if (!isOpen()) {
        return ids;
    }
    const QString region = homeRegion();
    if (!m_phones || m_phones->region() != region) {
        m_phones = std::make_unique<PhoneNumbers>(region);
    }
    QSet<qint64> seen;
    const QString e164 = m_phones->e164(number);
    if (!e164.isEmpty()) {
        Statement q(m_db, "SELECT DISTINCT p.contact_id FROM phones p JOIN contacts c ON c.id = p.contact_id" VISIBLE " WHERE p.e164 = ? AND c.deleted = 0" VISIBLE_WHERE);
        q.bind(1, e164);
        while (q.step() == Statement::Row) {
            if (!seen.contains(q.int64(0))) {
                seen.insert(q.int64(0));
                ids.append(q.int64(0));
            }
        }
    }
    const QString suffix = PhoneNumbers::minMatch(number);
    if (suffix.isEmpty()) {
        return ids;
    }
    Statement q(m_db, "SELECT p.contact_id, p.raw, p.e164 FROM phones p JOIN contacts c ON c.id = p.contact_id" VISIBLE " WHERE p.min_match = ? AND c.deleted = 0" VISIBLE_WHERE);
    q.bind(1, suffix);
    while (q.step() == Statement::Row) {
        const qint64 id = q.int64(0);
        if (seen.contains(id)) {
            continue;
        }
        // Two different E.164 forms are different numbers.
        if (!e164.isEmpty() && !q.isNull(2)) {
            continue;
        }
        if (m_phones->matches(q.text(1), number)) {
            seen.insert(id);
            ids.append(id);
        }
    }
    return ids;
}

QList<qint64> Reader::findByEmail(const QString &address)
{
    QList<qint64> ids;
    if (!isOpen()) {
        return ids;
    }
    Statement q(m_db, "SELECT DISTINCT e.contact_id FROM emails e JOIN contacts c ON c.id = e.contact_id" VISIBLE " WHERE e.address_folded = ? AND c.deleted = 0" VISIBLE_WHERE);
    q.bind(1, VCard::foldEmail(address));
    while (q.step() == Statement::Row) {
        ids.append(q.int64(0));
    }
    return ids;
}

}
