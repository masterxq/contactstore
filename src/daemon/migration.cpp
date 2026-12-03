// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "migration.h"
#include "schema.h"
#include "sqlite.h"
#include "store.h"
#include "vcard.h"

#include <KConfig>
#include <KConfigGroup>

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>

namespace ContactStore
{

namespace
{
const QString stateKey = QStringLiteral("kpeoplevcard_import");
const QString stateImported = QStringLiteral("imported");
const QString stateDone = QStringLiteral("done");

struct SourceFile {
    QString path; // as the vCard backend built it: base dir + relative path
    QString relative;
    QList<QByteArray> cards;
};

QList<SourceFile> readSources(const QString &dir)
{
    QList<SourceFile> files;
    if (!QFileInfo(dir).isDir()) {
        return files;
    }
    QDirIterator it(dir, {QStringLiteral("*.vcf"), QStringLiteral("*.vcard")}, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString path = it.next();
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) {
            continue;
        }
        SourceFile s;
        s.path = path;
        s.relative = QDir(dir).relativeFilePath(path);
        s.cards = VCard::split(f.readAll());
        files.append(s);
    }
    std::sort(files.begin(), files.end(), [](const SourceFile &a, const SourceFile &b) {
        return a.relative < b.relative;
    });
    return files;
}

// Relative path, position in the file and content hash of one card.
QString sourceKey(const SourceFile &f, int index)
{
    const QByteArray hash = QCryptographicHash::hash(f.cards.at(index), QCryptographicHash::Sha256).toHex();
    return f.relative + QLatin1Char('#') + QString::number(index) + QLatin1Char(':') + QString::fromLatin1(hash);
}
}

Migration::Migration(Store &store, const QString &dataDir, const QString &configDir)
    : m_store(store)
    , m_dataDir(dataDir)
    , m_configDir(configDir)
{
}

QString Migration::sourceDir() const
{
    return m_dataDir + QLatin1String("/kpeoplevcard");
}

QString Migration::importedDir() const
{
    return m_dataDir + QLatin1String("/kpeoplevcard-imported");
}

Migration::Outcome Migration::run(const PersonMoved &personMoved, QString *message, int *imported)
{
    const QString state = m_store.meta(stateKey);
    if (state == stateDone) {
        return Outcome::AlreadyDone;
    }
    const QList<SourceFile> files = readSources(sourceDir());

    // Step 1: all cards into the local address book, one transaction.
    QHash<QString, qint64> ids;
    QList<Store::ImportItem> items;
    for (const SourceFile &f : files) {
        for (int i = 0; i < f.cards.size(); ++i) {
            items.append({sourceKey(f, i), f.cards.at(i)});
        }
    }
    if (!items.isEmpty() && !m_store.hasFreeSpace(SpaceReserve)) {
        *message = QStringLiteral("less than %1 MiB free, import postponed").arg(SpaceReserve >> 20);
        return Outcome::Retry;
    }
    const Store::Result result = m_store.importContacts(LocalAddressBookId, items, &ids);
    if (!result.ok()) {
        *message = QStringLiteral("import failed: %1").arg(result.message);
        return Outcome::Retry;
    }
    if (imported) {
        *imported = int(result.id);
    }
    if (state != stateImported && !m_store.setMeta(stateKey, stateImported)) {
        *message = QStringLiteral("cannot record the import: %1").arg(m_store.database().errorText());
        return Outcome::Retry;
    }

    // Step 2: merged persons follow their contacts. The vCard backend named a
    // contact after its file and showed only the first card of it.
    const QString persondb = m_dataDir + QLatin1String("/kpeople/persondb");
    if (!files.isEmpty() && QFileInfo::exists(persondb)) {
        Database db;
        if (!db.open(persondb, Database::Mode::Write) || !db.exec("PRAGMA busy_timeout = 5000")) {
            *message = QStringLiteral("cannot open persondb: %1").arg(db.errorText());
            return Outcome::Retry;
        }
        Statement table(db, "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'persons'");
        if (table.step() == Statement::Row) {
            struct Move {
                QString oldUri;
                QString newUri;
                QString person;
            };
            QList<Move> moves;
            Transaction t(db);
            if (!t.isActive()) {
                *message = QStringLiteral("persondb busy: %1").arg(db.errorText());
                return Outcome::Retry;
            }
            Statement find(db, "SELECT personID FROM persons WHERE contactID = ?");
            Statement move(db, "UPDATE persons SET contactID = ? WHERE contactID = ?");
            for (const SourceFile &f : files) {
                if (f.cards.isEmpty()) {
                    continue;
                }
                const qint64 id = ids.value(sourceKey(f, 0));
                if (!id) {
                    continue;
                }
                const QString oldUri = QLatin1String("vcard:/") + f.path;
                find.reset();
                find.bind(1, oldUri);
                if (find.step() != Statement::Row) {
                    continue;
                }
                const QString person = QLatin1String("kpeople://") + QString::number(find.int64(0));
                const QString newUri = QLatin1String(UriScheme) + QLatin1String(":/") + QString::number(id);
                move.reset();
                move.bind(1, newUri).bind(2, oldUri);
                if (!move.run()) {
                    *message = QStringLiteral("persondb update failed: %1").arg(db.errorText());
                    return Outcome::Retry;
                }
                moves.append({oldUri, newUri, person});
            }
            if (!t.commit()) {
                *message = QStringLiteral("persondb commit failed: %1").arg(db.errorText());
                return Outcome::Retry;
            }
            if (personMoved) {
                for (const Move &m : std::as_const(moves)) {
                    personMoved(m.oldUri, m.newUri, m.person);
                }
            }
        }
    }

    // Step 3: the vCard backend goes off, so new contacts are not written to
    // both sources, and its files move aside (kept, not deleted).
    {
        KConfig config(m_configDir + QLatin1String("/kpeoplerc"), KConfig::SimpleConfig);
        KConfigGroup plugins(&config, QStringLiteral("Plugins"));
        plugins.writeEntry("KPeopleVCardEnabled", false);
        if (!config.sync()) {
            *message = QStringLiteral("cannot write kpeoplerc");
            return Outcome::Retry;
        }
    }
    if (QFileInfo(sourceDir()).isDir()) {
        QString target = importedDir();
        for (int n = 2; QFileInfo::exists(target); ++n) {
            target = importedDir() + QLatin1Char('-') + QString::number(n);
        }
        if (!QDir().rename(sourceDir(), target)) {
            *message = QStringLiteral("cannot rename %1").arg(sourceDir());
            return Outcome::Retry;
        }
    }
    if (!m_store.setMeta(stateKey, stateDone)) {
        *message = QStringLiteral("cannot record the import: %1").arg(m_store.database().errorText());
        return Outcome::Retry;
    }
    return Outcome::Done;
}

}
