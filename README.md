# contactstore

One contact database for all applications that use KPeople (contacts, dialer, messages, mail). Contacts live in
address books of accounts: "On the phone" and, with synchronisation, address books of online accounts.

- **contactstored** is the only process that writes the database. It is a systemd user service, started over
  D-Bus when an application changes something, and it ends after 60 seconds without calls while no account is
  synchronised. It also synchronises CardDAV accounts (see below). Every change is one SQLite transaction: on a full disk nothing is written halfway and the caller
  gets an error.
- The **KPeople plugin** `contactstore` runs inside every KPeople application and reads the database directly
  (SQLite WAL: readers never block the writer, a frozen application holds up nothing). It keeps a narrow list of
  the contacts in memory (id, name, first number and address, photo id) and reads phone numbers, addresses, photos
  and the vCard only when asked. Phone number lookups use an index, without loading the contacts.
- Contacts are vCards. The service keeps the text as given, stores embedded photos apart (once per distinct
  photo, with a thumbnail for lists) and puts the photo back into the vCard it hands out, so every exported vCard
  is complete.

## D-Bus interface

`io.github.masterxq.ContactStore1` at `/io/github/masterxq/ContactStore1` on the session bus, described in
[data/io.github.masterxq.ContactStore1.xml](data/io.github.masterxq.ContactStore1.xml):

| Call | |
|---|---|
| `Create(t addressbook, ay vcard) -> t id` | new contact; address book 0 = default |
| `Update(t id, ay vcard, t expected_serial)` | replace the vCard; `Conflict` if the contact changed since `expected_serial` (0: no check); the UID stays |
| `Delete(t id)` | |
| `SetDefaultAddressBook(t)`, `SetAddressBookVisible(t, b)`, `SetAccountEnabled(t, b)` | |
| `SetHomeRegion(s)` | region (ISO 3166-1) for numbers without country code; default from the system locale |
| `GetAccounts() -> aa{sv}` | accounts with synchronisation state: `id`, `kind`, `name`, `icon`, `enabled`, `state`, `message`, `lastSync`, `note`, `noteTime` |
| `GetAddressBooks() -> aa{sv}` | `id`, `account`, `name`, `readOnly`, `visible`, `isDefault`, `contacts`, `error` (why the last run could not synchronise it, empty otherwise) |
| `Sync(t account)` | synchronise an account (0: all); waits for the user and the network |
| `RequestAccount(s parent_window)` | let the user pick or create a CardDAV account in KOnlineAccounts |
| signal `Changed(t serial)` | contacts changed |
| signal `AddressBooksChanged()` | accounts or address books changed |
| signal `SyncStateChanged(t account, u state, s message)` | 0 idle, 1 waiting, 2 running, 3 failed, 4 disk full, 5 access denied |

Errors: `io.github.masterxq.ContactStore1.Error.DiskFull`, `.Conflict`, `.ReadOnly`, `.NotFound`, `.Invalid`,
`.Failed`, `.Unavailable`.

## Database

`$XDG_DATA_HOME/contactstore/contacts.db`, schema version 2 (`meta.schema_version`; readers refuse other
versions, the service upgrades older databases). Every change to a contact sets `contacts.serial` to the next value of `meta.serial`; readers remember
the last serial they saw and read the rows with a greater one. Deleted contacts stay as rows with `deleted = 1`
for 7 days (longer while a deletion waits for upload); `meta.min_serial` tells readers that saw less to reload.
Contact ids are never reused. Phone numbers are indexed in E.164 form (libphonenumber) and by their last 7 digits.

## KPeople plugin

Contact URIs are `contactstore:/<id>`, address book ids `contactstore:/addressbooks/<id>`. Besides the standard
properties, contacts have `addressBook`, `addressBookName`, `accountName`, `accountIcon`, `accountKind`,
`readOnly` and `sortKey` (given, additional and family name without honorific prefixes and suffixes, case folded;
the display name for contacts without a name). `PictureProperty` is the thumbnail (at most 256 pixels), `VCardProperty` the full vCard with the
original photo.

With `TUXLING` the plugin is a `KPeople::BasePersonsDataSourceV3` (address books, `createContact`, `findContacts`
for phone numbers and e-mail addresses, `contactsChanged`, `addressBooksChanged`); this needs a KPeople with these
additions. Without it the plugin works with every KPeople 6 as a writable data source.

KPeople reports only whether a change worked. Applications that want the reason call `lastError()` on the data
source object through Qt's meta-object system (`KPeople::PersonPluginManager::dataSource("contactstore")`, no
link-time dependency): the error name (`DiskFull`, `Conflict`, `ReadOnly`, `NotFound`, `Invalid`, `Failed`) of the
last change through this data source in the process that failed, empty after one that succeeded.

## Taking over the KPeople vCard backend

At its start the service takes over the vCards in `$XDG_DATA_HOME/kpeoplevcard` once: all cards of all files go
into "On the phone" in one transaction, merged persons in KPeople's `persondb` follow, the vCard backend is
switched off in `kpeoplerc` (`[Plugins] KPeopleVCardEnabled=false`) and the folder is renamed to
`kpeoplevcard-imported`. A crash or a full disk (below 32 MiB free the import waits) leaves no duplicates; the
next start goes on.

## CardDAV synchronisation

Accounts come from KOnlineAccounts (`org.kde.KOnlineAccounts`, today the Nextcloud provider): the service is the
application `io.github.masterxq.contactstore` there (a hidden desktop entry with
`X-KDE-OnlineAccounts-Types=carddav`, so the account settings offer it), and an account appears once the user
grants it access, in the settings or through `RequestAccount`. It reads URL, user name and password from
KOnlineAccounts for every run and keeps none of them. An account removed in KOnlineAccounts leaves the database
with its contacts; nothing is deleted on the server.

The service finds the address books of the account (current-user-principal, addressbook-home-set) and keeps
every address book in step in both directions with KDAV: local changes go up first (If-Match/If-None-Match),
then the changes of the server come down (sync-collection, RFC 6578; servers without it are listed in full),
in batches of 50 vCards, each batch one transaction. The sync token moves only after the last batch, so an
interrupted run fetches the same changes again. An address book the server answers with an HTTP error is left
for the next run (`error` in `GetAddressBooks`); the account fails only when none of its address books could be
synchronised.

An address book whose privileges (`current-user-privilege-set`) do not let the user write is read-only: no new
contacts, changes or deletions there, and it cannot be the default address book (the default falls back to the
phone). Local changes it got before it was known as read-only are not uploaded: contacts created on the phone move
to the address book on the phone, changes and deletions of server contacts are dropped and the server state is
fetched again (account `note`). KDAV reads these privileges for CardDAV from 6.32.0-1+pd1 on; with an older KDAV
every address book counts as writable.

When both sides changed a contact, it is merged per property against the last common state: numbers, e-mail
addresses, postal addresses and other multi-valued properties merge as sets; a property changed on one side
takes that side; changed differently on both sides, the server wins and the account notes the conflict (state
`note`, details in the journal). A contact deleted here and changed on the server comes back; one changed here
and deleted on the server is uploaded again.

It runs only while the user is at the device: with `TUXLING` it follows the wake state of PowerDevil
(`org.kde.Solid.PowerManagement.WakeState`, Awake only), otherwise logind (`PrepareForSleep`) and the screen
saver (locked or just resumed: wait). It takes no inhibitor and sets no wakeups. Triggers: 10 s after the user
came back for accounts last synchronised more than 15 minutes ago, every 15 minutes while awake, 5 s after a
local change, `Sync()`, a new account, the network coming back. Leaving the awake state, a suspend or the loss of
the network stops a run. Below 32 MiB of free storage a run stops before it takes over server data
(state 4).

`contactstore-session.service` starts the service at the start of a session while it follows accounts, when
KOnlineAccounts is configured, or while vCards wait to be taken over. `contactstore-session.path` starts it
whenever the KOnlineAccounts configuration changes, so an account granted or removed while the service did not
run is seen at once.

## Building

    cmake -B build -G Ninja -DCMAKE_INSTALL_PREFIX=/usr [-DTUXLING=ON] && ninja -C build && ctest --test-dir build

Needs Qt 6 (Core, Gui, DBus, Concurrent, Network), KDE Frameworks 6 (People, Contacts, Config, CoreAddons, DAV),
libphonenumber, SQLite and, for the tests, `dbus-run-session` and Radicale (the synchronisation test is skipped
without it). The tests run on private session buses and start the service of the build tree; the
synchronisation test runs a Radicale server on the loopback interface and plays KOnlineAccounts, PowerDevil,
the screen saver and logind itself.

Debian packages: `debian/build.sh` (`TUXLING=1` or `0`).

## License

LGPL-2.1-or-later; build files BSD-3-Clause. Parts of this project were written with the help of an AI assistant.
