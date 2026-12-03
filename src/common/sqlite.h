// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <QByteArray>
#include <QString>

struct sqlite3;
struct sqlite3_stmt;

namespace ContactStore
{

/*
 * Thin RAII wrapper around one SQLite connection. Every failing call keeps
 * the SQLite result code, so callers can tell a full disk from other errors.
 */
class Database
{
public:
    enum class Mode {
        Write, // read-write, creates the file
        Read, // read-write without create, query_only: may set up the WAL index
    };

    Database() = default;
    ~Database();
    Database(const Database &) = delete;
    Database &operator=(const Database &) = delete;

    bool open(const QString &path, Mode mode);
    void close();
    bool isOpen() const
    {
        return m_db != nullptr;
    }
    sqlite3 *handle() const
    {
        return m_db;
    }

    // Runs one or more statements without results.
    bool exec(const char *sql);

    qint64 lastInsertId() const;
    int changes() const;

    int errorCode() const
    {
        return m_rc;
    }
    QString errorText() const
    {
        return m_error;
    }
    // SQLITE_FULL, or an I/O error caused by ENOSPC.
    bool diskFull() const;

    void setError(int rc);

private:
    sqlite3 *m_db = nullptr;
    int m_rc = 0;
    int m_errno = 0;
    QString m_error;
};

class Statement
{
public:
    enum Result {
        Row,
        Done,
        Error,
    };

    Statement(Database &db, const char *sql);
    ~Statement();
    Statement(const Statement &) = delete;
    Statement &operator=(const Statement &) = delete;

    bool isValid() const
    {
        return m_stmt != nullptr;
    }

    // Parameters are 1-based as in SQLite.
    Statement &bind(int index, qint64 value);
    Statement &bind(int index, const QString &value); // null QString binds NULL
    Statement &bindBlob(int index, const QByteArray &value); // null QByteArray binds NULL
    Statement &bindNull(int index);

    Result step();
    // Steps to completion, true on Done.
    bool run();
    void reset();

    qint64 int64(int column) const;
    QString text(int column) const;
    QByteArray blob(int column) const;
    bool isNull(int column) const;

private:
    Database &m_db;
    sqlite3_stmt *m_stmt = nullptr;
};

// BEGIN IMMEDIATE ... COMMIT; rolls back when destroyed without commit().
class Transaction
{
public:
    explicit Transaction(Database &db, bool immediate = true);
    ~Transaction();
    bool isActive() const
    {
        return m_active;
    }
    bool commit();
    void rollback();

private:
    Database &m_db;
    bool m_active = false;
};

}
