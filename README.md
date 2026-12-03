# contactstore

One contact database for all applications that use KPeople (contacts, dialer, messages, mail). Contacts live in
address books of accounts: "On the phone" and, with synchronisation, address books of online accounts.

- **contactstored** is the only process that writes the database. It is a systemd user service, started over
  D-Bus when an application changes something, and it ends after 60 seconds without calls while no account is
  synchronised. Every change is one SQLite transaction: on a full disk nothing is written halfway and the caller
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
| signal `Changed(t serial)` | contacts changed |
| signal `AddressBooksChanged()` | accounts or address books changed |

Errors: `io.github.masterxq.ContactStore1.Error.DiskFull`, `.Conflict`, `.ReadOnly`, `.NotFound`, `.Invalid`,
`.Failed`.

## Database

`$XDG_DATA_HOME/contactstore/contacts.db`, schema version 1 (`meta.schema_version`; readers refuse other
versions). Every change to a contact sets `contacts.serial` to the next value of `meta.serial`; readers remember
the last serial they saw and read the rows with a greater one. Deleted contacts stay as rows with `deleted = 1`
for 7 days (longer while a deletion waits for upload); `meta.min_serial` tells readers that saw less to reload.
Contact ids are never reused. Phone numbers are indexed in E.164 form (libphonenumber) and by their last 7 digits.

## KPeople plugin

Contact URIs are `contactstore:/<id>`, address book ids `contactstore:/addressbooks/<id>`. Besides the standard
properties, contacts have `addressBook`, `addressBookName`, `accountName`, `accountIcon`, `accountKind` and
`readOnly`. `PictureProperty` is the thumbnail (at most 256 pixels), `VCardProperty` the full vCard with the
original photo.

With `MOBLIX` the plugin is a `KPeople::BasePersonsDataSourceV3` (address books, `createContact`, `findContacts`
for phone numbers and e-mail addresses, `contactsChanged`, `addressBooksChanged`); this needs a KPeople with these
additions. Without it the plugin works with every KPeople 6 as a writable data source.

## Taking over the KPeople vCard backend

At its start the service takes over the vCards in `$XDG_DATA_HOME/kpeoplevcard` once: all cards of all files go
into "On the phone" in one transaction, merged persons in KPeople's `persondb` follow, the vCard backend is
switched off in `kpeoplerc` (`[Plugins] KPeopleVCardEnabled=false`) and the folder is renamed to
`kpeoplevcard-imported`. A crash or a full disk (below 32 MiB free the import waits) leaves no duplicates; the
next start goes on. `contactstore-import.service` starts the service once per session while that folder has
files.

## Building

    cmake -B build -G Ninja -DCMAKE_INSTALL_PREFIX=/usr [-DMOBLIX=ON] && ninja -C build && ctest --test-dir build

Needs Qt 6 (Core, Gui, DBus, Concurrent), KDE Frameworks 6 (People, Contacts, Config, CoreAddons), libphonenumber,
SQLite and, for the tests, `dbus-run-session`. The tests run on private session buses and start the service of
the build tree.

Debian packages: `debian/build.sh` (`MOBLIX=1` or `0`).

## License

LGPL-2.1-or-later; build files BSD-3-Clause. Parts of this project were written with the help of an AI assistant.
