// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include "reader.h"

#include <KPeopleBackend/AbstractEditableContact>
#include <KPeopleBackend/AllContactsMonitor>
#include <KPeopleBackend/BasePersonsDataSource>
#include <KPeopleBackend/ContactMonitor>

#include <QCache>
#include <QFutureWatcher>
#include <QImage>
#include <QObject>
#include <QSharedPointer>

namespace ContactStore
{

// Database connection, address books and service calls shared by the data
// source, its monitor and all contact objects of one process.
class Shared : public QObject
{
    Q_OBJECT
public:
    explicit Shared(const QString &path);

    QString path() const
    {
        return m_path;
    }
    Reader &reader()
    {
        return m_reader;
    }
    QHash<qint64, AddressBookInfo> &addressBooks()
    {
        return m_books;
    }
    // Opens the database if it exists now and reads the address books.
    bool ensureOpen();
    void reloadAddressBooks();
    QImage picture(const QString &hash);
    // Whether the row is shown: not deleted, in a visible address book.
    bool isVisible(const ContactRow &row) const;
    // Emits storeChanged() from now on for changes of any process.
    void watchStore();

    // Synchronous call of the service; the change it made is applied before
    // returning, so the caller's model shows it at once.
    bool call(const QString &method, const QVariantList &args, QVariant *result = nullptr);
    // Error of the last call that failed (DiskFull, Conflict, ReadOnly,
    // NotFound, Invalid, Failed), empty after a call that succeeded.
    QString lastError() const
    {
        return m_lastError;
    }
    void setLastError(const QString &error)
    {
        m_lastError = error;
    }

    static QString uri(qint64 id);
    static qint64 idFromUri(const QString &uri);
    // Address book ids: contactstore:/addressbooks/<n>; a bare number is accepted.
    static QString addressBookUri(qint64 id);
    static qint64 addressBookFromUri(const QString &uri);

Q_SIGNALS:
    void refreshRequested();
    // Contacts or address books changed; the address books are reloaded.
    void storeChanged();

private Q_SLOTS:
    void onStoreChanged();
    void onAddressBooksChanged();

private:
    bool m_watching = false;
    QString m_path;
    Reader m_reader;
    QHash<qint64, AddressBookInfo> m_books;
    QCache<QString, QImage> m_pictures;
    QString m_lastError;
};
using SharedPtr = QSharedPointer<Shared>;

class Contact : public KPeople::AbstractEditableContact
{
public:
    Contact(const SharedPtr &shared, const ContactRow &row);

    void setRow(const ContactRow &row)
    {
        m_row = row;
    }
    const ContactRow &row() const
    {
        return m_row;
    }

    QVariant customProperty(const QString &key) const override;
    bool setCustomProperty(const QString &key, const QVariant &value) override;

private:
    SharedPtr m_shared;
    ContactRow m_row;
};

// One contact, read on its own: lets KPeople::PersonData show a contact
// without loading all contacts into the process.
class ContactWatch : public KPeople::ContactMonitor
{
    Q_OBJECT
public:
    ContactWatch(const SharedPtr &shared, const QString &uri);

private Q_SLOTS:
    void reload();

private:
    SharedPtr m_shared;
    qint64 m_id;
    ContactRow m_row;
    bool m_present = false;
};

class Monitor : public KPeople::AllContactsMonitor
{
    Q_OBJECT
public:
    explicit Monitor(const SharedPtr &shared);
    ~Monitor() override;

    QMap<QString, KPeople::AbstractContact::Ptr> contacts() override;

private Q_SLOTS:
    void onChanged(qulonglong serial);
    void onAddressBooksChanged();

private:
    struct Snapshot {
        Reader::State state = Reader::State::Missing;
        QList<ContactRow> rows;
        qint64 serial = 0;
    };
    static Snapshot load(const QString &path);
    void initialLoadDone();
    void applyDelta();
    void reloadAll();
    bool isVisible(const ContactRow &row) const;
    void apply(const ContactRow &row);

    SharedPtr m_shared;
    QMap<QString, KPeople::AbstractContact::Ptr> m_contacts;
    QFutureWatcher<Snapshot> m_watcher;
    qint64 m_serial = 0;
    bool m_loaded = false;
};

#ifdef CONTACTSTORE_KPEOPLE_V3
using DataSourceBase = KPeople::BasePersonsDataSourceV3;
#else
using DataSourceBase = KPeople::BasePersonsDataSourceV2;
#endif

class DataSource : public DataSourceBase
{
    Q_OBJECT
public:
    DataSource(QObject *parent, const QVariantList &args = QVariantList());
    ~DataSource() override;

    QString sourcePluginId() const override;
#ifdef CONTACTSTORE_KPEOPLE_V3
    QList<KPeople::AddressBook> addressBooks() const override;
    QString defaultAddressBook() const override;
    QString createContact(const QVariantMap &properties) override;
    QStringList findContacts(const QString &property, const QString &value) override;
#else
    bool addContact(const QVariantMap &properties) override;
#endif
    bool deleteContact(const QString &uri) override;

    // Contact URIs with this phone number or e-mail address.
    QStringList findByPhoneNumber(const QString &number);
    QStringList findByEmail(const QString &address);

    // Error name of the last change through this data source in this process
    // that failed (DiskFull, Conflict, ReadOnly, NotFound, Invalid, Failed),
    // empty after a change that succeeded. Applications call it through the
    // meta-object system to tell the user why a change failed.
    Q_INVOKABLE QString lastError() const;

protected:
    KPeople::AllContactsMonitor *createAllContactsMonitor() override;
    KPeople::ContactMonitor *createContactMonitor(const QString &contactUri) override;

#ifdef CONTACTSTORE_KPEOPLE_V3
private Q_SLOTS:
    void onChanged();

private:
    qint64 m_serial = -1;
#endif

private:
    qint64 create(const QVariantMap &properties);
    SharedPtr m_shared;
};

}
