// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "contactstoreplugin.h"
#include "schema.h"

#include <KPluginFactory>

#include <QDBusConnection>
#include <QDBusMessage>
#include <QLoggingCategory>
#include <QSet>
#include <QtConcurrentRun>

Q_LOGGING_CATEGORY(CONTACTSTORE_PLUGIN, "contactstore.kpeople", QtInfoMsg)

using namespace KPeople;

namespace ContactStore
{

namespace
{
// Service calls may first start the service (D-Bus activation).
constexpr int CallTimeout = 25000;
// Decoded thumbnails kept per process, in KiB.
constexpr int PictureCacheKiB = 4096;
}

Shared::Shared(const QString &path)
    : m_path(path)
    , m_pictures(PictureCacheKiB)
{
}

bool Shared::ensureOpen()
{
    if (m_reader.isOpen()) {
        return true;
    }
    if (m_reader.open(m_path) == Reader::State::SchemaMismatch) {
        qCWarning(CONTACTSTORE_PLUGIN) << "database schema of" << m_path << "is not" << SchemaVersion;
    }
    reloadAddressBooks();
    return m_reader.isOpen();
}

void Shared::reloadAddressBooks()
{
    // A failed read keeps the books known so far: with none, every contact
    // would count as hidden and leave the lists.
    if (!m_reader.addressBooks(&m_books) && m_reader.isOpen()) {
        qCWarning(CONTACTSTORE_PLUGIN) << "cannot read the address books of" << m_path;
    }
}

QImage Shared::picture(const QString &hash)
{
    if (hash.isEmpty()) {
        return QImage();
    }
    if (QImage *cached = m_pictures.object(hash)) {
        return *cached;
    }
    QImage image = QImage::fromData(m_reader.thumbnail(hash));
    if (!image.isNull()) {
        m_pictures.insert(hash, new QImage(image), qMax<qsizetype>(1, image.sizeInBytes() / 1024));
    }
    return image;
}

bool Shared::isVisible(const ContactRow &row) const
{
    if (row.deleted) {
        return false;
    }
    const auto it = m_books.constFind(row.addressBookId);
    return it != m_books.constEnd() && it->visible;
}

void Shared::watchStore()
{
    if (m_watching) {
        return;
    }
    m_watching = true;
    QDBusConnection bus = QDBusConnection::sessionBus();
    // No sender: matching the signal must not start the service.
    bus.connect(QString(), QLatin1String(ObjectPath), QLatin1String(Interface), QStringLiteral("Changed"), this, SLOT(onStoreChanged()));
    bus.connect(QString(), QLatin1String(ObjectPath), QLatin1String(Interface), QStringLiteral("AddressBooksChanged"), this, SLOT(onAddressBooksChanged()));
    connect(this, &Shared::refreshRequested, this, &Shared::onStoreChanged);
}

void Shared::onStoreChanged()
{
    Q_EMIT storeChanged();
}

void Shared::onAddressBooksChanged()
{
    reloadAddressBooks();
    Q_EMIT storeChanged();
}

bool Shared::call(const QString &method, const QVariantList &args, QVariant *result)
{
    QDBusMessage message =
        QDBusMessage::createMethodCall(QLatin1String(ServiceName), QLatin1String(ObjectPath), QLatin1String(Interface), method);
    message.setArguments(args);
    const QDBusMessage reply = QDBusConnection::sessionBus().call(message, QDBus::Block, CallTimeout);
    if (reply.type() != QDBusMessage::ReplyMessage) {
        qCWarning(CONTACTSTORE_PLUGIN) << method << "failed:" << reply.errorName() << reply.errorMessage();
        const QString prefix = QLatin1String(Interface) + QLatin1String(".Error.");
        m_lastError = reply.errorName().startsWith(prefix) ? reply.errorName().mid(prefix.size()) : QStringLiteral("Failed");
        return false;
    }
    m_lastError.clear();
    if (result && !reply.arguments().isEmpty()) {
        *result = reply.arguments().constFirst();
    }
    Q_EMIT refreshRequested();
    return true;
}

QString Shared::uri(qint64 id)
{
    return QLatin1String(UriScheme) + QLatin1String(":/") + QString::number(id);
}

qint64 Shared::idFromUri(const QString &uri)
{
    const QString prefix = QLatin1String(UriScheme) + QLatin1String(":/");
    if (!uri.startsWith(prefix)) {
        return 0;
    }
    bool ok = false;
    const qint64 id = QStringView(uri).mid(prefix.size()).toLongLong(&ok);
    return ok ? id : 0;
}

QString Shared::addressBookUri(qint64 id)
{
    return QLatin1String(UriScheme) + QLatin1String(":/addressbooks/") + QString::number(id);
}

qint64 Shared::addressBookFromUri(const QString &uri)
{
    const QString prefix = QLatin1String(UriScheme) + QLatin1String(":/addressbooks/");
    const QStringView number = uri.startsWith(prefix) ? QStringView(uri).mid(prefix.size()) : QStringView(uri);
    bool ok = false;
    const qint64 id = number.toLongLong(&ok);
    return ok ? id : 0;
}

Contact::Contact(const SharedPtr &shared, const ContactRow &row)
    : m_shared(shared)
    , m_row(row)
{
}

QVariant Contact::customProperty(const QString &key) const
{
    if (key == NameProperty) {
        return m_row.displayName;
    }
    if (key == PhoneNumberProperty) {
        return m_row.primaryPhone.isEmpty() ? QVariant() : QVariant(m_row.primaryPhone);
    }
    if (key == EmailProperty) {
        return m_row.primaryEmail.isEmpty() ? QVariant() : QVariant(m_row.primaryEmail);
    }
    if (key == PictureProperty) {
        const QImage image = m_shared->picture(m_row.photoHash);
        return image.isNull() ? QVariant() : QVariant(image);
    }
    if (key == AllPhoneNumbersProperty) {
        QVariantList numbers;
        const QStringList all = m_shared->reader().phoneNumbers(m_row.id);
        for (const QString &n : all) {
            numbers.append(n);
        }
        return numbers;
    }
    if (key == AllEmailsProperty) {
        return m_shared->reader().emails(m_row.id);
    }
    if (key == VCardProperty) {
        return m_shared->reader().vcard(m_row.id);
    }
    const AddressBookInfo book = m_shared->addressBooks().value(m_row.addressBookId);
    if (key == QLatin1String("addressBook")) {
        return Shared::addressBookUri(m_row.addressBookId);
    }
    if (key == QLatin1String("addressBookName")) {
        return book.name;
    }
    if (key == QLatin1String("accountName")) {
        return book.accountName;
    }
    if (key == QLatin1String("accountIcon")) {
        return book.accountIcon;
    }
    if (key == QLatin1String("accountKind")) {
        return book.accountKind;
    }
    if (key == QLatin1String("readOnly")) {
        return book.readOnly;
    }
    if (key == QLatin1String("sortKey")) {
        return m_row.sortKey;
    }
    return QVariant();
}

bool Contact::setCustomProperty(const QString &key, const QVariant &value)
{
    if (key != VCardProperty) {
        return false;
    }
    return m_shared->call(QStringLiteral("Update"),
                          {QVariant::fromValue(qulonglong(m_row.id)), value.toByteArray(), QVariant::fromValue(qulonglong(m_row.serial))});
}

ContactWatch::ContactWatch(const SharedPtr &shared, const QString &uri)
    : ContactMonitor(uri)
    , m_shared(shared)
    , m_id(Shared::idFromUri(uri))
{
    m_shared->watchStore();
    connect(m_shared.data(), &Shared::storeChanged, this, &ContactWatch::reload);
    reload();
}

void ContactWatch::reload()
{
    ContactRow row;
    const bool present = m_shared->ensureOpen() && m_shared->reader().contact(m_id, &row) && m_shared->isVisible(row);
    if (!present) {
        if (m_present) {
            m_present = false;
            setContact(AbstractContact::Ptr());
        }
        return;
    }
    if (m_present && row.serial == m_row.serial && row.addressBookId == m_row.addressBookId) {
        return;
    }
    m_row = row;
    if (m_present) {
        // KPeople keeps the contact object of a person (MetaContact) and
        // expects the data source to change that object.
        const AbstractContact::Ptr current = contact();
        static_cast<Contact *>(current.data())->setRow(row);
        setContact(current);
        return;
    }
    m_present = true;
    setContact(AbstractContact::Ptr(new Contact(m_shared, row)));
}

Monitor::Monitor(const SharedPtr &shared)
    : m_shared(shared)
{
    QDBusConnection bus = QDBusConnection::sessionBus();
    // No sender: matching the signal must not start the service.
    bus.connect(QString(), QLatin1String(ObjectPath), QLatin1String(Interface), QStringLiteral("Changed"), this, SLOT(onChanged(qulonglong)));
    bus.connect(QString(), QLatin1String(ObjectPath), QLatin1String(Interface), QStringLiteral("AddressBooksChanged"), this, SLOT(onAddressBooksChanged()));
    connect(m_shared.data(), &Shared::refreshRequested, this, [this] {
        if (m_loaded) {
            applyDelta();
        }
    });
    connect(&m_watcher, &QFutureWatcher<Snapshot>::finished, this, &Monitor::initialLoadDone);
    m_watcher.setFuture(QtConcurrent::run(&Monitor::load, m_shared->path()));
}

Monitor::~Monitor()
{
    m_watcher.waitForFinished();
}

Monitor::Snapshot Monitor::load(const QString &path)
{
    // A connection of its own: this runs in a worker thread.
    Snapshot s;
    Reader reader;
    s.state = reader.open(path);
    if (s.state == Reader::State::Open && !reader.loadAll(&s.rows, &s.serial)) {
        s.state = Reader::State::Failed;
    }
    return s;
}

QMap<QString, AbstractContact::Ptr> Monitor::contacts()
{
    return m_contacts;
}

bool Monitor::isVisible(const ContactRow &row) const
{
    return m_shared->isVisible(row);
}

void Monitor::initialLoadDone()
{
    const Snapshot s = m_watcher.result();
    if (s.state == Reader::State::SchemaMismatch || s.state == Reader::State::Failed) {
        qCWarning(CONTACTSTORE_PLUGIN) << "cannot read" << m_shared->path();
        emitInitialFetchComplete(false);
        return;
    }
    m_shared->ensureOpen();
    // Models created before the list was read took contacts() while it was
    // still empty; they learn about each contact through contactAdded.
    for (const ContactRow &row : s.rows) {
        const QString uri = Shared::uri(row.id);
        const AbstractContact::Ptr contact(new Contact(m_shared, row));
        m_contacts.insert(uri, contact);
        Q_EMIT contactAdded(uri, contact);
    }
    m_serial = s.serial;
    m_loaded = true;
    emitInitialFetchComplete(true);
    // Changes made while the list was loading.
    applyDelta();
}

void Monitor::onChanged(qulonglong serial)
{
    if (m_loaded && qint64(serial) != m_serial) {
        applyDelta();
    }
}

void Monitor::onAddressBooksChanged()
{
    if (m_loaded) {
        m_shared->reloadAddressBooks();
        reloadAll();
    }
}

void Monitor::apply(const ContactRow &row)
{
    const QString uri = Shared::uri(row.id);
    const auto it = m_contacts.find(uri);
    const bool visible = isVisible(row);
    if (it == m_contacts.end()) {
        if (visible) {
            AbstractContact::Ptr contact(new Contact(m_shared, row));
            m_contacts.insert(uri, contact);
            Q_EMIT contactAdded(uri, contact);
        }
        return;
    }
    if (!visible) {
        m_contacts.erase(it);
        Q_EMIT contactRemoved(uri);
        return;
    }
    auto *contact = static_cast<Contact *>(it->data());
    if (contact->row().serial != row.serial || contact->row().addressBookId != row.addressBookId) {
        contact->setRow(row);
        Q_EMIT contactChanged(uri, *it);
    }
}

void Monitor::applyDelta()
{
    if (!m_shared->reader().isOpen()) {
        if (m_shared->ensureOpen()) {
            reloadAll();
        }
        return;
    }
    QList<ContactRow> rows;
    qint64 serial = 0;
    if (!m_shared->reader().changedSince(m_serial, &rows, &serial)) {
        // Tombstones were purged, or the database went away.
        reloadAll();
        return;
    }
    for (const ContactRow &row : std::as_const(rows)) {
        apply(row);
    }
    m_serial = serial;
}

void Monitor::reloadAll()
{
    if (!m_shared->ensureOpen()) {
        return;
    }
    QList<ContactRow> rows;
    qint64 serial = 0;
    if (!m_shared->reader().loadAll(&rows, &serial)) {
        return;
    }
    QSet<QString> present;
    for (const ContactRow &row : std::as_const(rows)) {
        present.insert(Shared::uri(row.id));
        apply(row);
    }
    const QStringList known = m_contacts.keys();
    for (const QString &uri : known) {
        if (!present.contains(uri)) {
            m_contacts.remove(uri);
            Q_EMIT contactRemoved(uri);
        }
    }
    m_serial = serial;
}

DataSource::DataSource(QObject *parent, const QVariantList &args)
    : DataSourceBase(parent, args)
    , m_shared(new Shared(databasePath()))
{
#ifdef CONTACTSTORE_KPEOPLE_V3
    QDBusConnection bus = QDBusConnection::sessionBus();
    bus.connect(QString(), QLatin1String(ObjectPath), QLatin1String(Interface), QStringLiteral("Changed"), this, SLOT(onChanged()));
    bus.connect(QString(), QLatin1String(ObjectPath), QLatin1String(Interface), QStringLiteral("AddressBooksChanged"), this, SIGNAL(addressBooksChanged()));
    connect(m_shared.data(), &Shared::refreshRequested, this, &DataSource::onChanged);
    if (m_shared->ensureOpen()) {
        m_serial = m_shared->reader().currentSerial();
    }
#endif
}

DataSource::~DataSource() = default;

QString DataSource::sourcePluginId() const
{
    return QLatin1String(UriScheme);
}

AllContactsMonitor *DataSource::createAllContactsMonitor()
{
    return new Monitor(m_shared);
}

ContactMonitor *DataSource::createContactMonitor(const QString &contactUri)
{
    if (!Shared::idFromUri(contactUri)) {
        return DataSourceBase::createContactMonitor(contactUri);
    }
    return new ContactWatch(m_shared, contactUri);
}

qint64 DataSource::create(const QVariantMap &properties)
{
    const QByteArray vcard = properties.value(QStringLiteral("vcard")).toByteArray();
    if (vcard.isEmpty()) {
        return 0;
    }
    const QString book = properties.value(QStringLiteral("addressBook")).toString();
    const qint64 bookId = book.isEmpty() ? 0 : Shared::addressBookFromUri(book);
    if (!book.isEmpty() && !bookId) {
        qCWarning(CONTACTSTORE_PLUGIN) << "not an address book of this source:" << book;
        m_shared->setLastError(QStringLiteral("NotFound"));
        return 0;
    }
    QVariant id;
    if (!m_shared->call(QStringLiteral("Create"), {QVariant::fromValue(qulonglong(bookId)), vcard}, &id)) {
        return 0;
    }
    return qint64(id.toULongLong());
}

#ifdef CONTACTSTORE_KPEOPLE_V3
QList<KPeople::AddressBook> DataSource::addressBooks() const
{
    QList<KPeople::AddressBook> out;
    if (!m_shared->ensureOpen()) {
        return out;
    }
    QList<AddressBookInfo> books = m_shared->addressBooks().values();
    std::sort(books.begin(), books.end(), [](const AddressBookInfo &a, const AddressBookInfo &b) {
        return a.id < b.id;
    });
    for (const AddressBookInfo &info : std::as_const(books)) {
        if (!info.visible) {
            continue;
        }
        KPeople::AddressBook book(Shared::addressBookUri(info.id));
        book.setName(info.name);
        book.setAccountId(QString::number(info.accountId));
        book.setAccountName(info.accountName);
        book.setIconName(info.accountIcon);
        book.setReadOnly(info.readOnly);
        out.append(book);
    }
    return out;
}

QString DataSource::defaultAddressBook() const
{
    if (!m_shared->ensureOpen()) {
        // The service creates the database with the local address book.
        return Shared::addressBookUri(LocalAddressBookId);
    }
    return Shared::addressBookUri(m_shared->reader().defaultAddressBook());
}

QString DataSource::createContact(const QVariantMap &properties)
{
    const qint64 id = create(properties);
    return id ? Shared::uri(id) : QString();
}

QStringList DataSource::findContacts(const QString &property, const QString &value)
{
    if (property == KPeople::AbstractContact::PhoneNumberProperty) {
        return findByPhoneNumber(value);
    }
    if (property == KPeople::AbstractContact::EmailProperty) {
        return findByEmail(value);
    }
    return DataSourceBase::findContacts(property, value);
}

void DataSource::onChanged()
{
    if (!m_shared->ensureOpen()) {
        return;
    }
    QList<ContactRow> rows;
    qint64 serial = 0;
    if (m_serial < 0 || !m_shared->reader().changedSince(m_serial, &rows, &serial)) {
        // Unknown starting point: any contact may have changed.
        m_serial = m_shared->reader().currentSerial();
        Q_EMIT contactsChanged(QStringList());
        return;
    }
    m_serial = serial;
    QStringList uris;
    for (const ContactRow &row : std::as_const(rows)) {
        uris.append(Shared::uri(row.id));
    }
    if (!uris.isEmpty()) {
        Q_EMIT contactsChanged(uris);
    }
}
#else
bool DataSource::addContact(const QVariantMap &properties)
{
    return create(properties) != 0;
}
#endif

bool DataSource::deleteContact(const QString &uri)
{
    const qint64 id = Shared::idFromUri(uri);
    if (!id) {
        return false;
    }
    return m_shared->call(QStringLiteral("Delete"), {QVariant::fromValue(qulonglong(id))});
}

QStringList DataSource::findByPhoneNumber(const QString &number)
{
    QStringList uris;
    if (!m_shared->ensureOpen()) {
        return uris;
    }
    const QList<qint64> ids = m_shared->reader().findByPhone(number);
    for (const qint64 id : ids) {
        uris.append(Shared::uri(id));
    }
    return uris;
}

QString DataSource::lastError() const
{
    return m_shared->lastError();
}

QStringList DataSource::findByEmail(const QString &address)
{
    QStringList uris;
    if (!m_shared->ensureOpen()) {
        return uris;
    }
    const QList<qint64> ids = m_shared->reader().findByEmail(address);
    for (const qint64 id : ids) {
        uris.append(Shared::uri(id));
    }
    return uris;
}

}

K_PLUGIN_FACTORY_WITH_JSON(ContactStoreFactory, "contactstore.json", registerPlugin<ContactStore::DataSource>();)

#include "contactstoreplugin.moc"
