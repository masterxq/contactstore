// SPDX-FileCopyrightText: 2026 masterxq
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <QByteArray>
#include <QList>
#include <QString>
#include <QStringList>

#include <optional>

namespace ContactStore
{

// What the store keeps of one vCard: the text without embedded photo data,
// the photo apart, and the fields the index tables and readers need.
struct ParsedContact {
    struct Phone {
        QString raw;
        int type = 0; // KContacts::PhoneNumber::Type flags
        bool pref = false;
    };
    struct Email {
        QString address;
        QString type;
        bool pref = false;
    };

    QByteArray vcard; // CRLF line ends, inline PHOTO removed, UID present
    QString uid;
    QString displayName;
    // Order of the contact in lists: given name, additional names and family
    // name without honorific prefixes and suffixes, case folded; the display
    // name if the contact has no name.
    QString sortKey;
    QList<Phone> phones;
    QList<Email> emails;
    QByteArray photo; // original bytes, empty without an embedded photo
    QString photoMime;

    QString primaryPhone() const;
    QString primaryEmail() const;
};

namespace VCard
{
// Splits a file into its BEGIN:VCARD ... END:VCARD blocks.
QList<QByteArray> split(const QByteArray &data);

// Parses one vCard. No value if it is not a vCard or carries no data at all.
// A missing UID is generated.
std::optional<ParsedContact> parse(const QByteArray &vcard);

// Replaces or inserts the UID property.
QByteArray withUid(const QByteArray &vcard, const QString &uid);

// The stored text with the photo embedded again (form after the vCard
// VERSION: 2.1/3.0 ENCODING=b with TYPE, 4.0 data: URI).
QByteArray withPhoto(const QByteArray &vcard, const QByteArray &photo, const QString &mime);

// Case-folded e-mail address for lookups.
QString foldEmail(const QString &address);

// Three-way merge of a contact changed on both sides, per property against
// base (the last common state; empty if unknown). Properties that can hold
// several values (TEL, EMAIL, ADR, ...) merge as sets: additions of both sides
// stay, a removal counts when the other side kept the value unchanged. Any
// other property changed on one side only takes that side's value; changed
// differently on both sides, the server value wins and the local one is
// reported in conflicts ("NAME: value"). Frame, UID and PRODID come from the
// server, REV is dropped.
struct MergeResult {
    QByteArray vcard;
    QStringList conflicts;
    bool sameAsServer = false; // nothing of the local copy is left to upload
};
MergeResult merge(const QByteArray &base, const QByteArray &local, const QByteArray &server);
}

}
