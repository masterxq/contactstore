// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "reader.h"
#include "schema.h"
#include "store.h"
#include "testutil.h"

#include <QImage>
#include <QRandomGenerator>
#include <QTemporaryDir>
#include <QTest>

using namespace ContactStore;

namespace
{
QByteArray noiseJpeg(int size)
{
    QImage image(size, size, QImage::Format_RGB32);
    QRandomGenerator rng(42);
    for (int y = 0; y < size; ++y) {
        auto *line = reinterpret_cast<quint32 *>(image.scanLine(y));
        for (int x = 0; x < size; ++x) {
            line[x] = rng.generate() | 0xff000000;
        }
    }
    QByteArray out;
    QBuffer buffer(&out);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "JPEG", 95);
    return out;
}

qint64 count(Store &store, const char *sql)
{
    Statement q(store.database(), sql);
    return q.step() == Statement::Row ? q.int64(0) : -1;
}
}

class StoreTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_dir;
    QString m_path;
    std::unique_ptr<Store> m_store;

private Q_SLOTS:
    void init()
    {
        m_path = m_dir.filePath(QStringLiteral("db/contacts.db"));
        QFile::remove(m_path);
        QFile::remove(m_path + QStringLiteral("-wal"));
        QFile::remove(m_path + QStringLiteral("-shm"));
        m_store = std::make_unique<Store>();
        QString error;
        QVERIFY2(m_store->open(m_path, &error), qPrintable(error));
        QVERIFY(m_store->setHomeRegion(QStringLiteral("DE")).ok());
    }

    void schema()
    {
        Reader reader;
        QCOMPARE(reader.open(m_path), Reader::State::Open);
        QCOMPARE(reader.defaultAddressBook(), LocalAddressBookId);
        QHash<qint64, AddressBookInfo> books;
        QVERIFY(reader.addressBooks(&books));
        QCOMPARE(books.size(), 1);
        QCOMPARE(books.value(1).accountKind, QStringLiteral("local"));
        QVERIFY(books.value(1).visible);
        QCOMPARE(m_store->meta(QStringLiteral("schema_version")).toInt(), SchemaVersion);
        {
            Statement mode(m_store->database(), "PRAGMA journal_mode");
            QCOMPARE(mode.step(), Statement::Row);
            QCOMPARE(mode.text(0), QStringLiteral("wal"));
        }

        Reader missing;
        QCOMPARE(missing.open(m_dir.filePath(QStringLiteral("none.db"))), Reader::State::Missing);
        QVERIFY(m_store->setMeta(QStringLiteral("schema_version"), QStringLiteral("99")));
        QCOMPARE(m_store->meta(QStringLiteral("schema_version")), QStringLiteral("99"));
        Reader newer;
        QCOMPARE(newer.open(m_path), Reader::State::SchemaMismatch);
        QVERIFY(m_store->setMeta(QStringLiteral("schema_version"), QString::number(SchemaVersion)));
    }

    void upgradeFromVersion1()
    {
        QVERIFY(m_store->addAccount(QStringLiteral("carddav"), QStringLiteral("k1"), QStringLiteral("Cloud"), QString()).ok());
        // Back to the layout of version 1.
        QVERIFY(m_store->database().exec("ALTER TABLE accounts DROP COLUMN sync_state;"
                                         "ALTER TABLE accounts DROP COLUMN sync_note;"
                                         "ALTER TABLE accounts DROP COLUMN sync_note_time;"
                                         "UPDATE meta SET value = 1 WHERE key = 'schema_version';"));
        m_store = std::make_unique<Store>();
        QString error;
        QVERIFY2(m_store->open(m_path, &error), qPrintable(error));
        QCOMPARE(m_store->meta(QStringLiteral("schema_version")).toInt(), SchemaVersion);
        const qint64 id = m_store->accountForKoaId(QStringLiteral("k1"));
        QVERIFY(id > 1);
        QVERIFY(m_store->setSyncOutcome(id, 3, QStringLiteral("boom"), 100).ok());
        QVERIFY(m_store->setSyncNote(id, QStringLiteral("note"), 101).ok());
        const Store::Account a = m_store->account(id);
        QCOMPARE(a.syncState, 3);
        QCOMPARE(a.lastError, QStringLiteral("boom"));
        QCOMPARE(a.note, QStringLiteral("note"));
        QCOMPARE(a.noteTime, 101);
        QVERIFY(m_store->setSyncOutcome(id, 0, QString(), 102).ok());
        QCOMPARE(m_store->account(id).syncState, 0);
        QCOMPARE(m_store->account(id).lastSync, 102);
        QVERIFY(m_store->account(id).lastError.isEmpty());
    }

    void mergeOnServerChange()
    {
        // A contact changed here and on the server is merged and stays
        // marked for upload against the new ETag.
        const qint64 account = m_store->addAccount(QStringLiteral("carddav"), QStringLiteral("k2"), QStringLiteral("Cloud"), QString()).id;
        const qint64 book = m_store->addAddressBook(account, QStringLiteral("https://dav.example/ab/"), QStringLiteral("AB"), false).id;
        QVERIFY(m_store->applyRemote(book, QStringLiteral("/ab/x.vcf"), QStringLiteral("e1"), TestUtil::card(QStringLiteral("X"), QStringLiteral("+49301"), QString(), QStringLiteral("x"))).ok());
        Statement q(m_store->database(), "SELECT id FROM contacts WHERE href = '/ab/x.vcf'");
        QCOMPARE(q.step(), Statement::Row);
        const qint64 contact = q.int64(0);
        QVERIFY(m_store->update(contact, TestUtil::card(QStringLiteral("X"), QStringLiteral("+49302"), QString(), QStringLiteral("x")), 0).ok());
        QList<Store::Note> notes;
        const Store::Result r = m_store->applyRemoteBatch(
            book,
            {{QStringLiteral("/ab/x.vcf"), QStringLiteral("e2"), TestUtil::card(QStringLiteral("X"), QStringLiteral("+49301"), QStringLiteral("x@example.org"), QStringLiteral("x"))}},
            {},
            &notes);
        QVERIFY2(r.ok(), qPrintable(r.message));
        QVERIFY(notes.isEmpty());
        const QList<Store::Pending> pending = m_store->pendingUploads(book);
        QCOMPARE(pending.size(), 1);
        QCOMPARE(pending.at(0).etag, QStringLiteral("e2"));
        // Number changed here (301 -> 302), mail added there.
        QVERIFY(pending.at(0).vcard.contains("+49302"));
        QVERIFY(!pending.at(0).vcard.contains("+49301"));
        QVERIFY(pending.at(0).vcard.contains("x@example.org"));
        // The same state again changes nothing.
        QVERIFY(m_store->applyRemoteBatch(book, {{QStringLiteral("/ab/x.vcf"), QStringLiteral("e2"), QByteArray("BEGIN:VCARD\r\nFN:Y\r\nEND:VCARD\r\n")}}, {}, &notes).ok());
        QCOMPARE(m_store->pendingUploads(book).at(0).etag, QStringLiteral("e2"));
        QVERIFY(m_store->pendingUploads(book).at(0).vcard.contains("+49302"));
    }

    void createUpdateDelete()
    {
        Reader reader;
        QCOMPARE(reader.open(m_path), Reader::State::Open);

        const Store::Result a = m_store->create(0, TestUtil::card(QStringLiteral("Anna"), QStringLiteral("030 1234567"), QStringLiteral("Anna@Example.org")));
        QVERIFY2(a.ok(), qPrintable(a.message));
        QVERIFY(a.changedContacts);
        QCOMPARE(m_store->serial(), 1);

        QList<ContactRow> rows;
        qint64 serial = 0;
        QVERIFY(reader.loadAll(&rows, &serial));
        QCOMPARE(serial, 1);
        QCOMPARE(rows.size(), 1);
        QCOMPARE(rows.at(0).id, a.id);
        QCOMPARE(rows.at(0).displayName, QStringLiteral("Anna"));
        QCOMPARE(rows.at(0).primaryPhone, QStringLiteral("030 1234567"));
        QCOMPARE(rows.at(0).primaryEmail, QStringLiteral("Anna@Example.org"));
        QCOMPARE(reader.phoneNumbers(a.id), QStringList{QStringLiteral("030 1234567")});
        QCOMPARE(count(*m_store, "SELECT count(*) FROM phones WHERE e164 = '+49301234567' AND min_match = '1234567'"), 1);
        QCOMPARE(count(*m_store, "SELECT dirty FROM contacts"), 0);

        // Update with the serial the reader saw.
        Store::Result u = m_store->update(a.id, TestUtil::card(QStringLiteral("Anna B"), QStringLiteral("0171 7654321")), 1);
        QVERIFY2(u.ok(), qPrintable(u.message));
        QCOMPARE(m_store->serial(), 2);
        // Stale serial: conflict, nothing written.
        u = m_store->update(a.id, TestUtil::card(QStringLiteral("Anna C")), 1);
        QCOMPARE(u.error, Store::Error::Conflict);
        QCOMPARE(m_store->serial(), 2);

        QVERIFY(reader.changedSince(1, &rows, &serial));
        QCOMPARE(serial, 2);
        QCOMPARE(rows.size(), 1);
        QCOMPARE(rows.at(0).displayName, QStringLiteral("Anna B"));
        QCOMPARE(reader.emails(a.id), QStringList());
        QCOMPARE(reader.findByPhone(QStringLiteral("+49 171 7654321")), QList<qint64>{a.id});
        QCOMPARE(reader.findByPhone(QStringLiteral("030 1234567")), QList<qint64>());

        // The UID never changes, whatever the update says.
        const QString uid = VCard::parse(reader.vcard(a.id))->uid;
        QVERIFY(m_store->update(a.id, TestUtil::card(QStringLiteral("Anna B"), {}, {}, QStringLiteral("other")), 0).ok());
        QCOMPARE(VCard::parse(reader.vcard(a.id))->uid, uid);

        const Store::Result d = m_store->remove(a.id);
        QVERIFY(d.ok());
        QVERIFY(reader.changedSince(2, &rows, &serial));
        QCOMPARE(rows.size(), 1);
        QVERIFY(rows.at(0).deleted);
        QVERIFY(reader.loadAll(&rows, &serial));
        QCOMPARE(rows.size(), 0);
        QCOMPARE(reader.vcard(a.id), QByteArray());
        QCOMPARE(count(*m_store, "SELECT count(*) FROM phones"), 0);

        QCOMPARE(m_store->remove(a.id).error, Store::Error::NotFound);
        QCOMPARE(m_store->update(a.id, TestUtil::card(QStringLiteral("X")), 0).error, Store::Error::NotFound);
        QCOMPARE(m_store->create(0, "garbage").error, Store::Error::Invalid);
        QCOMPARE(m_store->create(77, TestUtil::card(QStringLiteral("X"))).error, Store::Error::NotFound);
    }

    void uidCollision()
    {
        const Store::Result a = m_store->create(0, TestUtil::card(QStringLiteral("A"), {}, {}, QStringLiteral("same")));
        const Store::Result b = m_store->create(0, TestUtil::card(QStringLiteral("B"), {}, {}, QStringLiteral("same")));
        QVERIFY(a.ok() && b.ok());
        Reader reader;
        reader.open(m_path);
        QCOMPARE(VCard::parse(reader.vcard(a.id))->uid, QStringLiteral("same"));
        QVERIFY(VCard::parse(reader.vcard(b.id))->uid != QStringLiteral("same"));
    }

    void photos()
    {
        const QByteArray big = TestUtil::jpeg(800, 600, Qt::blue);
        const QByteArray small = TestUtil::jpeg(64, 64, Qt::green);
        const Store::Result a = m_store->create(0, TestUtil::withPhoto3(TestUtil::card(QStringLiteral("Big")), big));
        const Store::Result b = m_store->create(0, TestUtil::withPhoto3(TestUtil::card(QStringLiteral("Same")), big));
        const Store::Result c = m_store->create(0, TestUtil::withPhoto3(TestUtil::card(QStringLiteral("Small")), small));
        QVERIFY(a.ok() && b.ok() && c.ok());
        // One row per distinct photo; the vCard text carries no photo data.
        QCOMPARE(count(*m_store, "SELECT count(*) FROM photos"), 2);
        QCOMPARE(count(*m_store, "SELECT count(*) FROM contacts WHERE vcard LIKE '%PHOTO%'"), 0);

        Reader reader;
        reader.open(m_path);
        QList<ContactRow> rows;
        qint64 serial;
        reader.loadAll(&rows, &serial);
        QString bigHash;
        QString smallHash;
        for (const ContactRow &r : rows) {
            if (r.id == a.id) {
                bigHash = r.photoHash;
            } else if (r.id == c.id) {
                smallHash = r.photoHash;
            }
        }
        const QImage thumb = QImage::fromData(reader.thumbnail(bigHash));
        QCOMPARE(thumb.size(), QSize(Store::ThumbnailSize, Store::ThumbnailSize * 600 / 800));
        // A small photo is its own thumbnail.
        QCOMPARE(reader.thumbnail(smallHash), small);
        // Export carries the original.
        QCOMPARE(VCard::parse(reader.vcard(a.id))->photo, big);

        // Photos go when no contact uses them any more.
        QVERIFY(m_store->remove(a.id).ok());
        QCOMPARE(count(*m_store, "SELECT count(*) FROM photos"), 2);
        QVERIFY(m_store->update(b.id, TestUtil::card(QStringLiteral("Same")), 0).ok());
        QCOMPARE(count(*m_store, "SELECT count(*) FROM photos"), 1);
    }

    void diskFull()
    {
        QVERIFY(m_store->create(0, TestUtil::card(QStringLiteral("Before"))).ok());
        const qint64 serial = m_store->serial();
        const QByteArray limit = "PRAGMA max_page_count = " + QByteArray::number(count(*m_store, "PRAGMA page_count") + 4);
        QVERIFY(m_store->database().exec(limit.constData()));

        const Store::Result r = m_store->create(0, TestUtil::withPhoto3(TestUtil::card(QStringLiteral("Huge"), QStringLiteral("0301")), noiseJpeg(400)));
        QCOMPARE(r.error, Store::Error::DiskFull);
        // Nothing of the failed call is left.
        QCOMPARE(m_store->serial(), serial);
        QCOMPARE(count(*m_store, "SELECT count(*) FROM contacts"), 1);
        QCOMPARE(count(*m_store, "SELECT count(*) FROM photos"), 0);
        QCOMPARE(count(*m_store, "SELECT count(*) FROM phones"), 0);
        // Small writes that fit still work.
        QVERIFY(m_store->update(1, TestUtil::card(QStringLiteral("Before 2")), 0).ok());

        QVERIFY(m_store->database().exec("PRAGMA max_page_count = 1073741823"));
        QVERIFY(m_store->create(0, TestUtil::withPhoto3(TestUtil::card(QStringLiteral("Huge")), noiseJpeg(400))).ok());
    }

    void tombstonePurge()
    {
        const qint64 a = m_store->create(0, TestUtil::card(QStringLiteral("A"))).id;
        const qint64 b = m_store->create(0, TestUtil::card(QStringLiteral("B"))).id;
        QVERIFY(m_store->remove(a).ok()); // serial 3
        Reader reader;
        reader.open(m_path);
        QList<ContactRow> rows;
        qint64 serial;
        // Too young: stays.
        m_store->purgeTombstones(QDateTime::currentSecsSinceEpoch());
        QCOMPARE(count(*m_store, "SELECT count(*) FROM contacts WHERE deleted = 1"), 1);
        m_store->purgeTombstones(QDateTime::currentSecsSinceEpoch() + Store::TombstoneLifetime + 1);
        QCOMPARE(count(*m_store, "SELECT count(*) FROM contacts WHERE deleted = 1"), 0);
        QCOMPARE(m_store->meta(QStringLiteral("min_serial")).toLongLong(), 3);
        // A reader that missed the deletion must reload; one that saw it goes on.
        QVERIFY(!reader.changedSince(2, &rows, &serial));
        QVERIFY(reader.changedSince(3, &rows, &serial));
        QVERIFY(m_store->remove(b).ok());
        QVERIFY(reader.changedSince(3, &rows, &serial));
        QCOMPARE(rows.size(), 1);
        // Ids are never reused.
        QVERIFY(m_store->create(0, TestUtil::card(QStringLiteral("C"))).id > b);
    }

    void visibility()
    {
        const qint64 account = m_store->addAccount(QStringLiteral("carddav"), QStringLiteral("koa-1"), QStringLiteral("Cloud"), QStringLiteral("nextcloud")).id;
        const qint64 book = m_store->addAddressBook(account, QStringLiteral("https://dav/x/"), QStringLiteral("X"), false).id;
        QVERIFY(account > 1 && book > 1);
        const qint64 local = m_store->create(0, TestUtil::card(QStringLiteral("Local"), QStringLiteral("030 111111"))).id;
        const qint64 remote = m_store->create(book, TestUtil::card(QStringLiteral("Remote"), QStringLiteral("030 222222"))).id;
        QVERIFY(local && remote);
        QCOMPARE(count(*m_store, "SELECT dirty FROM contacts WHERE display_name = 'Remote'"), 1);

        Reader reader;
        reader.open(m_path);
        QList<ContactRow> rows;
        qint64 serial;
        QVERIFY(m_store->setAddressBookVisible(book, false).changedAddressBooks);
        reader.loadAll(&rows, &serial);
        QCOMPARE(rows.size(), 1);
        QCOMPARE(reader.findByPhone(QStringLiteral("030 222222")), QList<qint64>());
        QVERIFY(m_store->setAddressBookVisible(book, true).ok());
        QVERIFY(m_store->setAccountEnabled(account, false).ok());
        reader.loadAll(&rows, &serial);
        QCOMPARE(rows.size(), 1);
        QHash<qint64, AddressBookInfo> books;
        QVERIFY(reader.addressBooks(&books));
        QVERIFY(!books.value(book).visible);
        QVERIFY(m_store->setAccountEnabled(account, true).ok());

        QVERIFY(m_store->setDefaultAddressBook(book).ok());
        QCOMPARE(reader.defaultAddressBook(), book);
        QCOMPARE(m_store->addAddressBook(account, QStringLiteral("https://dav/ro/"), QStringLiteral("RO"), true).error, Store::Error::None);
        QCOMPARE(m_store->setDefaultAddressBook(book + 1).error, Store::Error::ReadOnly);
        QCOMPARE(m_store->create(book + 1, TestUtil::card(QStringLiteral("No"))).error, Store::Error::ReadOnly);
        QVERIFY(m_store->hasSyncAccounts());

        // Removing the account removes its contacts here, as tombstones that
        // readers see but that are never uploaded.
        const qint64 before = m_store->serial();
        QVERIFY(m_store->removeAccount(account).ok());
        QVERIFY(reader.changedSince(before, &rows, &serial));
        QCOMPARE(rows.size(), 1);
        QVERIFY(rows.at(0).deleted);
        QCOMPARE(count(*m_store, "SELECT count(*) FROM contacts WHERE dirty = 1"), 0);
        QCOMPARE(reader.defaultAddressBook(), LocalAddressBookId);
        QVERIFY(!m_store->hasSyncAccounts());
        QCOMPARE(m_store->removeAccount(LocalAccountId).error, Store::Error::Invalid);
    }

    void syncSupport()
    {
        const qint64 account = m_store->addAccount(QStringLiteral("carddav"), QString(), QStringLiteral("Cloud"), QString()).id;
        const qint64 book = m_store->addAddressBook(account, QStringLiteral("https://dav/a/"), QStringLiteral("A"), false).id;

        // From the server
        Store::Result r = m_store->applyRemote(book, QStringLiteral("/a/1.vcf"), QStringLiteral("e1"), TestUtil::card(QStringLiteral("S1"), {}, {}, QStringLiteral("s-1")));
        QVERIFY2(r.ok(), qPrintable(r.message));
        const qint64 id = r.id;
        QCOMPARE(m_store->pendingUploads(book).size(), 0);
        // Same ETag: nothing to do.
        const qint64 serial = m_store->serial();
        QVERIFY(m_store->applyRemote(book, QStringLiteral("/a/1.vcf"), QStringLiteral("e1"), TestUtil::card(QStringLiteral("S1"))).ok());
        QCOMPARE(m_store->serial(), serial);

        // Local change: dirty, base kept, server change now conflicts.
        QVERIFY(m_store->update(id, TestUtil::card(QStringLiteral("S1 local")), 0).ok());
        QCOMPARE(count(*m_store, "SELECT count(*) FROM contacts WHERE dirty = 1 AND base_vcard LIKE '%FN:S1%'"), 1);
        QCOMPARE(m_store->applyRemote(book, QStringLiteral("/a/1.vcf"), QStringLiteral("e2"), TestUtil::card(QStringLiteral("S1 server"))).error,
                 Store::Error::Conflict);
        QList<Store::Pending> pending = m_store->pendingUploads(book);
        QCOMPARE(pending.size(), 1);
        QCOMPARE(pending.at(0).href, QStringLiteral("/a/1.vcf"));
        QCOMPARE(pending.at(0).etag, QStringLiteral("e1"));
        QVERIFY(pending.at(0).vcard.contains("S1 local"));
        // Uploaded: clean again.
        QVERIFY(m_store->markUploaded(id, pending.at(0).serial, QStringLiteral("/a/1.vcf"), QStringLiteral("e3")).ok());
        QCOMPARE(m_store->pendingUploads(book).size(), 0);
        QCOMPARE(count(*m_store, "SELECT count(*) FROM contacts WHERE base_vcard IS NOT NULL"), 0);

        // New local contact: no href until uploaded; changed during upload stays dirty.
        const qint64 n = m_store->create(book, TestUtil::card(QStringLiteral("New"))).id;
        pending = m_store->pendingUploads(book);
        QCOMPARE(pending.size(), 1);
        QVERIFY(pending.at(0).href.isEmpty());
        QVERIFY(m_store->update(n, TestUtil::card(QStringLiteral("New 2")), 0).ok());
        QVERIFY(m_store->markUploaded(n, pending.at(0).serial, QStringLiteral("/a/new.vcf"), QStringLiteral("n1")).ok());
        pending = m_store->pendingUploads(book);
        QCOMPARE(pending.size(), 1);
        QCOMPARE(pending.at(0).href, QStringLiteral("/a/new.vcf"));

        // Deleted locally: tombstone to upload; then gone on the server too.
        QVERIFY(m_store->remove(id).ok());
        pending = m_store->pendingUploads(book);
        QCOMPARE(pending.size(), 2);
        QVERIFY(pending.at(0).deleted || pending.at(1).deleted);
        QVERIFY(m_store->applyRemoteDeletion(book, QStringLiteral("/a/1.vcf")).ok());
        QCOMPARE(m_store->pendingUploads(book).size(), 1);

        // Deleted on the server, unchanged here: gone here as well.
        const qint64 s2 = m_store->applyRemote(book, QStringLiteral("/a/2.vcf"), QStringLiteral("x"), TestUtil::card(QStringLiteral("S2"))).id;
        QVERIFY(m_store->applyRemoteDeletion(book, QStringLiteral("/a/2.vcf")).changedContacts);
        QCOMPARE(count(*m_store, QStringLiteral("SELECT deleted FROM contacts WHERE id = %1").arg(s2).toLatin1().constData()), 1);
        QCOMPARE(m_store->pendingUploads(book).size(), 1);
    }

    void sortKeysUpdated()
    {
        // Keys of an older definition are computed again when the store opens.
        const Store::Result r = m_store->create(0, "BEGIN:VCARD\r\nVERSION:3.0\r\nN:Huber;Anna;;Prof.;\r\nFN:Prof. Anna Huber\r\nEND:VCARD\r\n");
        QVERIFY(r.ok());
        {
            Statement old(m_store->database(), "UPDATE contacts SET sort_key = 'prof. anna huber'");
            QVERIFY(old.run());
        }
        QVERIFY(m_store->setMeta(QStringLiteral("sort_key_version"), QStringLiteral("0")));
        const qint64 serial = m_store->serial();
        m_store = std::make_unique<Store>();
        QString error;
        QVERIFY2(m_store->open(m_path, &error), qPrintable(error));
        QCOMPARE(count(*m_store, "SELECT count(*) FROM contacts WHERE sort_key = 'anna huber'"), 1);
        // Readers learn about it as a change.
        QVERIFY(m_store->serial() > serial);
        Reader reader;
        QCOMPARE(reader.open(m_path), Reader::State::Open);
        ContactRow row;
        QVERIFY(reader.contact(r.id, &row));
        QCOMPARE(row.sortKey, QStringLiteral("anna huber"));
    }

    void homeRegion()
    {
        QVERIFY(m_store->create(0, TestUtil::card(QStringLiteral("N"), QStringLiteral("01 23 45 67 89"))).ok());
        QCOMPARE(count(*m_store, "SELECT count(*) FROM phones WHERE e164 = '+33123456789'"), 0);
        QVERIFY(m_store->setHomeRegion(QStringLiteral("fr")).ok());
        QCOMPARE(m_store->homeRegion(), QStringLiteral("FR"));
        QCOMPARE(count(*m_store, "SELECT count(*) FROM phones WHERE e164 = '+33123456789'"), 1);
        QCOMPARE(m_store->setHomeRegion(QStringLiteral("France")).error, Store::Error::Invalid);
    }

    void findByEmail()
    {
        const qint64 id = m_store->create(0, TestUtil::card(QStringLiteral("M"), {}, QStringLiteral("Mixed.Case@Example.ORG"))).id;
        Reader reader;
        reader.open(m_path);
        QCOMPARE(reader.findByEmail(QStringLiteral("mixed.case@example.org")), QList<qint64>{id});
        QCOMPARE(reader.findByEmail(QStringLiteral("other@example.org")), QList<qint64>());
    }

    void cleanup()
    {
        m_store.reset();
    }
};

QTEST_GUILESS_MAIN(StoreTest)
#include "storetest.moc"
