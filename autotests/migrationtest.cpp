// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "migration.h"
#include "reader.h"
#include "schema.h"
#include "store.h"
#include "testutil.h"

#include <KConfig>
#include <KConfigGroup>

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QTest>

using namespace ContactStore;

namespace
{
void write(const QString &path, const QByteArray &data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(data);
}

qint64 count(Database &db, const char *sql)
{
    Statement q(db, sql);
    return q.step() == Statement::Row ? q.int64(0) : -1;
}
}

class MigrationTest : public QObject
{
    Q_OBJECT

    std::unique_ptr<QTemporaryDir> m_dir;
    QString m_data;
    QString m_config;
    std::unique_ptr<Store> m_store;

    QString vcardDir() const
    {
        return m_data + QStringLiteral("/kpeoplevcard");
    }

    void makePersonDb(const QList<std::pair<QString, int>> &rows)
    {
        QDir().mkpath(m_data + QStringLiteral("/kpeople"));
        Database db;
        QVERIFY(db.open(m_data + QStringLiteral("/kpeople/persondb"), Database::Mode::Write));
        QVERIFY(db.exec("CREATE TABLE persons (contactID VARCHAR UNIQUE NOT NULL, personID INT NOT NULL)"));
        Statement insert(db, "INSERT INTO persons VALUES (?, ?)");
        for (const auto &row : rows) {
            insert.reset();
            insert.bind(1, row.first).bind(2, row.second);
            QVERIFY(insert.run());
        }
    }

private Q_SLOTS:
    void init()
    {
        m_dir = std::make_unique<QTemporaryDir>();
        m_data = m_dir->filePath(QStringLiteral("data"));
        m_config = m_dir->filePath(QStringLiteral("config"));
        QDir().mkpath(m_config);
        m_store = std::make_unique<Store>();
        QString error;
        QVERIFY2(m_store->open(m_dir->filePath(QStringLiteral("contacts.db")), &error), qPrintable(error));
    }

    void full()
    {
        // Two cards in one file (the vCard backend showed only the first),
        // one in a subfolder with a photo, a file that is no vCard.
        write(vcardDir() + QStringLiteral("/a.vcf"),
              TestUtil::card(QStringLiteral("Anna"), QStringLiteral("030 111")) + TestUtil::card(QStringLiteral("Bert")));
        const QByteArray photo = TestUtil::jpeg(300, 300);
        write(vcardDir() + QStringLiteral("/own/c.vcard"), TestUtil::withPhoto3(TestUtil::card(QStringLiteral("Carl")), photo));
        write(vcardDir() + QStringLiteral("/notes.txt"), "not a contact");
        write(vcardDir() + QStringLiteral("/broken.vcf"), "garbage");
        makePersonDb({{QStringLiteral("vcard:/") + vcardDir() + QStringLiteral("/a.vcf"), 1},
                      {QStringLiteral("vcard:/") + vcardDir() + QStringLiteral("/own/c.vcard"), 1},
                      {QStringLiteral("akonadi://?item=5"), 2}});

        QList<QStringList> moved;
        QString message;
        int imported = 0;
        Migration migration(*m_store, m_data, m_config);
        const auto outcome = migration.run(
            [&moved](const QString &o, const QString &n, const QString &p) {
                moved.append({o, n, p});
            },
            &message,
            &imported);
        QVERIFY2(outcome == Migration::Outcome::Done, qPrintable(message));
        QCOMPARE(imported, 3);
        QCOMPARE(count(m_store->database(), "SELECT count(*) FROM contacts WHERE addressbook_id = 1 AND deleted = 0"), 3);
        QCOMPARE(count(m_store->database(), "SELECT count(*) FROM photos"), 1);

        // persondb follows the first card of each file.
        QCOMPARE(moved.size(), 2);
        Database persons;
        QVERIFY(persons.open(m_data + QStringLiteral("/kpeople/persondb"), Database::Mode::Read));
        QCOMPARE(count(persons, "SELECT count(*) FROM persons WHERE contactID LIKE 'vcard:%'"), 0);
        QCOMPARE(count(persons, "SELECT count(*) FROM persons WHERE contactID LIKE 'contactstore:/%' AND personID = 1"), 2);
        QCOMPARE(count(persons, "SELECT count(*) FROM persons WHERE contactID = 'akonadi://?item=5'"), 1);
        Reader reader;
        QCOMPARE(reader.open(m_dir->filePath(QStringLiteral("contacts.db"))), Reader::State::Open);
        for (const QStringList &m : std::as_const(moved)) {
            QCOMPARE(m.at(2), QStringLiteral("kpeople://1"));
            const qint64 id = m.at(1).mid(QStringLiteral("contactstore:/").size()).toLongLong();
            const QString name = VCard::parse(reader.vcard(id))->displayName;
            QVERIFY2(name == QStringLiteral("Anna") || name == QStringLiteral("Carl"), qPrintable(name));
        }

        // Backend off, files kept aside.
        KConfig config(m_config + QStringLiteral("/kpeoplerc"), KConfig::SimpleConfig);
        QCOMPARE(config.group(QStringLiteral("Plugins")).readEntry("KPeopleVCardEnabled", true), false);
        QVERIFY(!QFileInfo::exists(vcardDir()));
        QVERIFY(QFileInfo::exists(m_data + QStringLiteral("/kpeoplevcard-imported/own/c.vcard")));

        // Once only.
        write(vcardDir() + QStringLiteral("/late.vcf"), TestUtil::card(QStringLiteral("Late")));
        QCOMPARE(migration.run({}, &message), Migration::Outcome::AlreadyDone);
        QCOMPARE(count(m_store->database(), "SELECT count(*) FROM contacts"), 3);
    }

    void interruptedRunsAgainWithoutDuplicates()
    {
        write(vcardDir() + QStringLiteral("/a.vcf"), TestUtil::card(QStringLiteral("Anna"), {}, {}, QStringLiteral("dup")));
        write(vcardDir() + QStringLiteral("/b.vcf"), TestUtil::card(QStringLiteral("Bea"), {}, {}, QStringLiteral("dup")));
        makePersonDb({{QStringLiteral("vcard:/") + vcardDir() + QStringLiteral("/a.vcf"), 7}});

        // kpeoplerc cannot be written: stops after the import was committed.
        write(m_dir->filePath(QStringLiteral("blocked")), "file, not a folder");
        QString message;
        Migration blocked(*m_store, m_data, m_dir->filePath(QStringLiteral("blocked")));
        QCOMPARE(blocked.run({}, &message), Migration::Outcome::Retry);
        QCOMPARE(m_store->meta(QStringLiteral("kpeoplevcard_import")), QStringLiteral("imported"));
        QCOMPARE(count(m_store->database(), "SELECT count(*) FROM contacts"), 2);
        QVERIFY(QFileInfo::exists(vcardDir()));

        int moves = 0;
        Migration migration(*m_store, m_data, m_config);
        QCOMPARE(migration.run([&moves](const QString &, const QString &, const QString &) { ++moves; }, &message), Migration::Outcome::Done);
        QCOMPARE(count(m_store->database(), "SELECT count(*) FROM contacts"), 2);
        QCOMPARE(moves, 0); // persondb was already moved in the first run
        // Same UID in one address book: the second got a new one.
        QCOMPARE(count(m_store->database(), "SELECT count(DISTINCT uid) FROM contacts"), 2);
    }

    void diskFull()
    {
        write(vcardDir() + QStringLiteral("/a.vcf"), TestUtil::withPhoto3(TestUtil::card(QStringLiteral("Anna")), TestUtil::jpeg(900, 900)));
        write(vcardDir() + QStringLiteral("/b.vcf"), TestUtil::card(QStringLiteral("Bert")));
        const QByteArray limit = "PRAGMA max_page_count = " + QByteArray::number(count(m_store->database(), "PRAGMA page_count") + 2);
        QVERIFY(m_store->database().exec(limit.constData()));

        QString message;
        Migration migration(*m_store, m_data, m_config);
        QCOMPARE(migration.run({}, &message), Migration::Outcome::Retry);
        // Rolled back completely, the old backend stays.
        QCOMPARE(count(m_store->database(), "SELECT count(*) FROM contacts"), 0);
        QVERIFY(m_store->meta(QStringLiteral("kpeoplevcard_import")).isEmpty());
        QVERIFY(QFileInfo::exists(vcardDir() + QStringLiteral("/a.vcf")));
        QVERIFY(!QFileInfo::exists(m_config + QStringLiteral("/kpeoplerc")));

        QVERIFY(m_store->database().exec("PRAGMA max_page_count = 1073741823"));
        QCOMPARE(migration.run({}, &message), Migration::Outcome::Done);
        QCOMPARE(count(m_store->database(), "SELECT count(*) FROM contacts"), 2);
    }

    void nothingToImport()
    {
        QString message;
        Migration migration(*m_store, m_data, m_config);
        QCOMPARE(migration.run({}, &message), Migration::Outcome::Done);
        KConfig config(m_config + QStringLiteral("/kpeoplerc"), KConfig::SimpleConfig);
        QCOMPARE(config.group(QStringLiteral("Plugins")).readEntry("KPeopleVCardEnabled", true), false);
        QCOMPARE(migration.run({}, &message), Migration::Outcome::AlreadyDone);
    }

    void cleanup()
    {
        m_store.reset();
        m_dir.reset();
    }
};

QTEST_GUILESS_MAIN(MigrationTest)
#include "migrationtest.moc"
