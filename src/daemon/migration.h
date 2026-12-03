// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <QString>

#include <functional>

namespace ContactStore
{
class Store;

/*
 * One-time takeover of the vCard files of the KPeople vCard backend
 * ($XDG_DATA_HOME/kpeoplevcard): all cards of all files go into the local
 * address book in one transaction, merged persons in KPeople's persondb are
 * moved to the new contact URIs, the vCard backend is switched off in
 * kpeoplerc and the folder is renamed to kpeoplevcard-imported. Each step can
 * be repeated after a crash without creating duplicates.
 */
class Migration
{
public:
    enum class Outcome {
        Done, // finished now
        AlreadyDone,
        Retry, // left for the next start (disk full, persondb busy, ...)
    };

    // Called for each moved persondb entry after the commit, to send
    // org.kde.KPeople ContactRemovedFromPerson/ContactAddedToPerson.
    using PersonMoved = std::function<void(const QString &oldUri, const QString &newUri, const QString &personUri)>;

    // Free space kept on the file system; below it the import waits.
    static constexpr qint64 SpaceReserve = 32 * 1024 * 1024;

    Migration(Store &store, const QString &dataDir, const QString &configDir);
    Outcome run(const PersonMoved &personMoved, QString *message, int *imported = nullptr);

    QString sourceDir() const;
    QString importedDir() const;

private:
    Store &m_store;
    QString m_dataDir;
    QString m_configDir;
};

}
